/* open-field emulator: the Blackfin+ cycle model (--timing unit or --timing cpu). See src/timing.c.
 *
 * Off, nothing here runs. On, an instruction costs what GDB's model gave it (CYCLE_DELAY, core/bfin-sim.c), but for
 * the forms below, plus the stalls the ADSP-BF707's core would take:
 *
 *  - Branches. The BF70x has a dynamic branch predictor (EE-373: it learns each branch's target and, for a
 *    conditional one, its direction; a correctly predicted branch costs no more than any instruction: a 3-instruction
 *    loop ran in 3 cycles a turn). The firmware switches it on at its first instruction (BP_CFG 0x1fc0a000 =
 *    0x02778001, emu.log). Modelled as a table of the branches seen (2 ways, by the 8-byte fetch line); a hit with
 *    the right direction and target costs nothing; a miss falls back on the static rule GDB's model has (a taken
 *    branch 4 more cycles, a wrong guess 8 more). So GDB's fixed 5 / 9 for every jump, call and return is replaced.
 *  - 32-bit multiply (R *= R): the Blackfin+ core multiplies 32 x 32 in one pass (parameter).
 *  - Push and pop of several registers: a cycle each (GDB's fixed 14 and 11).
 *  - The pointer registers: a P or I register loaded from memory is ready for an address 4 cycles after the load
 *    issues, one moved in from a data register 5 cycles after (the Blackfin pipeline's address stage comes before
 *    the execute stage; GCC's bfin scheduler models the same: config/bfin/bfin.c, bfin_adjust_cost). A use sooner
 *    waits.
 *  - Memory. L1 (instructions 0x11a00000, data 0x11800000/0x11900000, scratch 0x11b00000) costs nothing. L2, the
 *    boot ROM and DDR go through the L1 caches as the firmware's CPLBs say (src/emu.c's report: every entry of
 *    theirs is cacheable and write-back, which allocates on a write miss too): a 16 KiB 4-way instruction cache and a 16 KiB 2-way
 *    data cache (bank A; bank B's upper half holds the firmware's data), 32-byte lines, LRU. A read miss waits for
 *    the line's first word and keeps the memory's port for the whole line; a store that misses fills its line the same
 *    way; a dirty line put out is written back through a write buffer (no wait until it is full). System registers cost a
 *    read across the system bus.
 * The cache and the predictor hold tags only: the data stays where the emulator keeps it.
 */
#include <stdlib.h>
#include <string.h>
#include "emu.h"

extern int tm_cpu;
/* wbuf (src/wbuf.c, --wbuf): the stores that leave the core are followed there. Every hook here is marked "wbuf" */
extern int wb_on;
u64 wb_put (int cls, u32 addr, u64 now, u32 hold); void wb_fill (u32 addr, u64 now, u32 hold);
u64 wb_sync (u32 pc, int ssync, u64 arrive, u64 now); void wb_pc (u32 pc, u64 now); int wb_watch_pc (u32 pc); void wb_init (void);
enum { WB_UNC = 0, WB_WT, WB_VICTIM, WB_FLUSH, WB_MMR };
#define WB_FILL(a, t, hold) do { if (__builtin_expect (wb_on, 0)) wb_fill (a, t, hold); } while (0)
typedef int64_t s64;
typedef int32_t s32;

static struct { const char *name; double v; const char *what; } cp[] = {
  { "bp", 1, "the dynamic branch predictor (0: only the static rule)" },
  { "bp_sets", 128, "the predictor's lines (8-byte fetch lines, 2 branches each)" },
  { "br_taken", 4, "a taken branch the predictor did not foresee: extra cycles (GDB: 5 in all)" },
  { "br_miss", 8, "a conditional branch guessed wrong: extra cycles (GDB: 9 in all)" },
  { "br_target_miss", 4, "a jump or return whose target was not the one predicted: extra cycles" },
  { "mul32", 1, "R *= R, cycles (GDB: 3)" },
  { "p_load_lat", 4, "a P/I register loaded from memory: cycles until an address may use it" },
  { "p_move_lat", 6, "a P/I register moved from a data register: cycles until an address may use it (GCC says 5; 6 fits the loader's CRC loop on the unit)" },
  { "ic_sets", 128, "instruction cache sets (4 ways, 32 bytes a line: 16 KiB)" },
  { "dc_sets", 256, "data cache sets (2 ways, 32 bytes a line: 16 KiB)" },
  { "ddr_first", 40, "a DDR line fill: cycles to the first word (calibrated: the loader's CRC loop, the guitar engine, the stage profiler, the tape screen's draw)" },
  { "ddr_line", 54, "a DDR line fill: cycles the port is held" },
  { "ddr_wr", 8, "a buffered write to DDR: cycles the port is held" },
  { "ddr_wb", 40, "a dirty line written back to DDR: cycles the port is held" },
  { "ddr_unc_rd", 45, "an uncached DDR read: cycles" },
  { "l2_first", 9, "an L2 SRAM (or boot ROM) line fill: cycles to the first word" },
  { "l2_line", 12, "an L2 line fill: cycles its port is held" },
  { "l2_wr", 2, "a buffered write to L2: cycles" },
  { "wb_depth", 8, "the core's write buffer: entries" },
  { "mmr_rd", 28, "a system register read (SCLK 100 MHz): cycles" },
  { "mmr_wr", 4, "a system register write (buffered): cycles" },
  { "cmmr_rd", 2, "a core register read: cycles" },
  { "irq", 6, "an interrupt's entry: cycles (the pipeline refilled)" },
  { 0, 0, 0 }
};
static double P (const char *n)
{
  for (int i = 0; cp[i].name; i++) if (!strcmp (cp[i].name, n)) return cp[i].v;
  fprintf (stderr, "timing: no parameter %s\n", n);
  exit (2);
}
int tm_cpu_param_set (const char *name, double v)
{
  for (int i = 0; cp[i].name; i++) if (!strcmp (cp[i].name, name)) { cp[i].v = v; return 0; }
  return -1;
}

/* the parameters as integers, read once */
static u32 k_bp, k_bp_sets, k_br_taken, k_br_miss, k_br_target, k_mul32, k_pld, k_pmv, k_ic_sets, k_dc_sets;
static u32 k_ddr_first, k_ddr_line, k_ddr_wr, k_ddr_wb, k_ddr_unc, k_l2_first, k_l2_line, k_l2_wr, k_wb_depth;
static u32 k_mmr_rd, k_mmr_wr, k_cmmr_rd, k_irq;

/* ------------------------------------------------------------------ what each 4 KiB page is */
enum { MK_L1 = 0, MK_L2, MK_ROM, MK_DDR, MK_UNC, MK_MMR, MK_CMMR };
int tm_page_kind (u32 a) { extern u8 *tm_mkind_get (void); u8 *m = tm_mkind_get (); return m ? m[a >> 12] : -1; }
static u8 *mkind;                 /* by page; refreshed with the CPLBs (src/emu.c calls tm_cpu_page for each RAM page) */
static u8 *mwt;                   /* by page: 1 where the CPLB says write-through (bit 14) */
/* a page's kind: `cacheable` is the data CPLB's word for it (bit 12, L1 cacheable), 0 without one or with the CPLBs
   off (the caches then do not run) */
u8 *tm_mkind_get (void) { return mkind; }
void tm_cpu_page (u32 pg, u32 cacheable)
{
  if (!mkind) {
    mkind = calloc (1 << 20, 1);
    mwt = calloc (1 << 20, 1);
    for (u32 p = 0; p < (1u << 20); p++) {
      u32 a = p << 12;
      mkind[p] = a >= 0x11800000 && a < 0x11c00000 ? MK_L1 : a >= 0x1fc00000 && a < 0x20000000 ? MK_CMMR
               : a >= 0x20000000 && a < 0x30000000 ? MK_MMR : MK_UNC;
    }
  }
  u32 a = pg << 12;
  if (a >= 0x11800000 && a < 0x11c00000) return;
  mwt[pg] = (cacheable >> 14) & 1;
  mkind[pg] = !(cacheable & 0x1000) ? MK_UNC : a >= 0x08000000 && a < 0x08100000 ? MK_L2
            : a >= 0x04000000 && a < 0x04100000 ? MK_ROM : MK_DDR;
}

/* ------------------------------------------------------------------ the caches (tags only) */
struct cline { u32 tag; u8 valid, dirty; u64 lru; };
static struct cline *ic, *dc;     /* sets x ways */
static u8 *dc_stale;              /* emulator-parity, --cache-model: by data cache entry, 1 when a DMA wrote memory under it */
extern int pa_cache;
void pa_cache_find (int what, u32 a, const char *who);
static u64 lru_clock;
static u64 port_free[3];          /* DDR, L2/ROM, (spare): when the port is free again */
static u64 wb_done[64];           /* the write buffer: when each entry has gone out (a ring) */
static u32 wb_head;
static u64 st_ifetch, st_imiss, st_dacc, st_dmiss, st_dwmiss, st_wback, st_unc, st_mmr, st_br, st_brmiss, st_brstatic;
static u64 st_stall_i, st_stall_d, st_stall_br, st_stall_wb, st_extra_pp, st_irq;
u64 tm_stall_reg;
#define st_stall_reg tm_stall_reg

static inline int port_of (u8 k) { return k == MK_DDR || k == MK_UNC ? 0 : 1; }
/* a transfer of `hold` cycles on the port of memory kind k, asked now: its start */
static inline u64 port_take (u8 k, u64 now, u32 hold)
{
  u64 *pf = &port_free[port_of (k)];
  u64 start = now > *pf ? now : *pf;
  *pf = start + hold;
  return start;
}
/* a write into the write buffer (a store that missed, or a line put out): the stall, if the buffer is full */
static u64 wbuf_put (u8 k, u64 now, u32 hold, int cls, u32 a)
{
  u64 stall = 0;
  u64 *slot = &wb_done[wb_head % k_wb_depth];
  if (*slot > now) { stall = *slot - now; now = *slot; }     /* full: wait for the oldest entry */
  u64 start = port_take (k, now, hold);
  *slot = start + hold;
  wb_head++;
  if (__builtin_expect (wb_on, 0)) stall += wb_put (cls, a, now, hold);   /* wbuf */
  return stall;
}
/* look up (and fill on a miss) the line holding address a in a cache of `sets` sets and `ways` ways; answers the
   way's entry, *hit 1 on a hit; on a miss the LRU way is the victim (its old state in *victim) */
static inline struct cline *lookup (struct cline *c, u32 sets, int ways, u32 a, int *hit, struct cline *victim)
{
  u32 line = a >> 5, set = line & (sets - 1);
  struct cline *s = c + set * ways, *v = s;
  for (int w = 0; w < ways; w++) {
    if (s[w].valid && s[w].tag == line) { s[w].lru = ++lru_clock; *hit = 1; return &s[w]; }
    if (!s[w].valid ? (v->valid || v > &s[w]) : (v->valid && s[w].lru < v->lru)) v = &s[w];
  }
  if (victim) *victim = *v;
  if (c == dc && dc_stale) dc_stale[v - dc] = 0;
  v->valid = 1; v->dirty = 0; v->tag = line; v->lru = ++lru_clock;
  *hit = 0;
  return v;
}

/* an instruction fetch of the 32-byte line at a: the stall */
static u64 ifetch (u32 a, u64 now)
{
  u8 k = mkind[a >> 12];
  if (k == MK_L1) return 0;
  st_ifetch++;
  int hit;
  lookup (ic, k_ic_sets, 4, a, &hit, 0);
  if (hit) return 0;
  st_imiss++;
  u32 first = k == MK_L2 || k == MK_ROM ? k_l2_first : k_ddr_first, line = k == MK_L2 || k == MK_ROM ? k_l2_line : k_ddr_line;
  u64 start = port_take (k, now, line);
  WB_FILL (a, now, line);   /* wbuf: asked at now (reads go before waiting writes there) */
  return start - now + first;
}

/* the core's own data access (src/emu.c, the bus's slow path): its stall goes onto the clock */
extern u64 emu_time;
void tm_data (u32 a, int size, int write)
{
  u8 k = mkind[a >> 12];
  if (k == MK_L1) return;
  /* (speed) a cached line that holds the whole access, a hit */
  if (k <= MK_DDR && !((a ^ (a + size - 1)) >> 5) && !(write && mwt[a >> 12])) {
    u32 line = a >> 5;
    struct cline *s = dc + (line & (k_dc_sets - 1)) * 2;
    struct cline *e = s[0].tag == line && s[0].valid ? &s[0] : s[1].tag == line && s[1].valid ? &s[1] : 0;
    if (e) {
      if (__builtin_expect (dc_stale != 0, 0) && dc_stale[e - dc]) pa_cache_find (write ? 3 : 2, a, 0);
      e->lru = ++lru_clock;
      e->dirty |= write;
      st_dacc++;
      return;
    }
  }
  u64 now = emu_time, stall = 0;
  st_dacc++;
  switch (k) {
  case MK_CMMR: if (!write) stall = k_cmmr_rd; break;
  case MK_MMR:
    st_mmr++;
    if (write) stall = wbuf_put (k, now, k_mmr_wr, WB_MMR, a);
    else stall = k_mmr_rd;
    break;
  case MK_UNC:
    st_unc++;
    if (write) stall = wbuf_put (k, now, k_ddr_wr, WB_UNC, a);
    else { u64 s = port_take (k, now, k_ddr_unc); stall = s - now + k_ddr_unc; WB_FILL (a, now, k_ddr_unc); /* wbuf */ }
    break;
  default: {
    u32 lines = ((a + size - 1) >> 5) != (a >> 5) ? 2 : 1;
    for (u32 i = 0; i < lines; i++) {
      u32 at = i ? (a + size - 1) : a;
      int hit;
      if (write && (mwt[at >> 12])) {
        /* write-through: a hit is written on too, a miss goes out through the buffer; nothing is allocated */
        u32 line = at >> 5, set = line & (k_dc_sets - 1);
        struct cline *s = dc + set * 2;
        struct cline *e = s[0].valid && s[0].tag == line ? &s[0] : s[1].valid && s[1].tag == line ? &s[1] : 0;
        if (e) e->lru = ++lru_clock;
        else st_dwmiss++;
        stall += wbuf_put (k, now + stall, k == MK_DDR ? k_ddr_wr : k_l2_wr, WB_WT, at);
      } else if (write) {
        /* write-back (the firmware's CPLBs): a hit dirties the line; a miss fills the line first, as a read */
        struct cline old;
        struct cline *e = lookup (dc, k_dc_sets, 2, at, &hit, &old);
        e->dirty = 1;
        if (!hit) {
          st_dwmiss++;
          if (old.valid && old.dirty) {
            st_wback++;
            u8 vk = mkind[(old.tag << 5) >> 12];
            stall += wbuf_put (vk, now + stall, vk == MK_DDR ? k_ddr_wb : k_l2_line, WB_VICTIM, old.tag << 5);
          }
          u32 first = k == MK_DDR ? k_ddr_first : k_l2_first, hold = k == MK_DDR ? k_ddr_line : k_l2_line;
          u64 t = now + stall, s = port_take (k, t, hold);
          WB_FILL (at, t, hold);   /* wbuf */
          stall += s - t + first;
        }
      } else {
        struct cline old;
        struct cline *e = lookup (dc, k_dc_sets, 2, at, &hit, &old);
        (void) e;
        if (!hit) {
          st_dmiss++;
          if (old.valid && old.dirty) {        /* the victim goes out first, through the buffer */
            st_wback++;
            u8 vk = mkind[(old.tag << 5) >> 12];
            stall += wbuf_put (vk, now + stall, vk == MK_DDR ? k_ddr_wb : k_l2_line, WB_VICTIM, old.tag << 5);
          }
          u32 first = k == MK_DDR ? k_ddr_first : k_l2_first, hold = k == MK_DDR ? k_ddr_line : k_l2_line;
          u64 t = now + stall, s = port_take (k, t, hold);
          WB_FILL (at, t, hold);   /* wbuf */
          stall += s - t + first;
        }
      }
    }
  } }
  if (stall) { st_stall_d += stall; emu_time += stall; }
}

/* emulator-parity, --cache-model: a DMA transfer of n bytes at a (write: into memory). The cache holds tags only, so
   what is modelled is where the cache and memory part: a DMA write under a line the cache holds leaves the cache with
   the old bytes (every CPU read of it until the line is filled again is stale: flagged in tm_data), and a DMA read of
   memory under a dirty line reads the bytes of before the CPU's writes. */
static u8 dma_kind_seen[8];
void tm_dma (u32 a, u32 n, int write, const char *who)
{
  if (!pa_cache || !dc || !n) return;
  if (!dc_stale) dc_stale = calloc (k_dc_sets * 2, 1);
  for (u32 line = a >> 5; line <= (a + n - 1) >> 5; line++) {
    u8 k = mkind[(line << 5) >> 12];
    if (!(dma_kind_seen[k] & (write ? 2 : 1))) { dma_kind_seen[k] |= write ? 2 : 1; pa_cache_find (k <= MK_DDR && k != MK_L1 ? 5 : 4, line << 5, who); }
    if (k == MK_L1 || k > MK_DDR) continue;
    struct cline *s = dc + (line & (k_dc_sets - 1)) * 2;
    for (int w = 0; w < 2; w++)
      if (s[w].valid && s[w].tag == line) {
        if (write) { dc_stale[&s[w] - dc] = 1; pa_cache_find (s[w].dirty ? 1 : 0, line << 5, who); }
        else if (s[w].dirty) pa_cache_find (6, line << 5, who);
      }
  }
}
/* for the self-test: is the line of a in the data cache (1), dirty (2), stale (4) */
int tm_dc_state (u32 a)
{
  u32 line = a >> 5;
  struct cline *s = dc + (line & (k_dc_sets - 1)) * 2;
  for (int w = 0; w < 2; w++) if (s[w].valid && s[w].tag == line) return 1 | (s[w].dirty ? 2 : 0) | (dc_stale && dc_stale[&s[w] - dc] ? 4 : 0);
  return 0;
}

/* the cache instructions: FLUSH, FLUSHINV (data), IFLUSH (instructions), PREFETCH */
static u64 cache_op (int op, u32 a, u64 now)
{
  u8 k = mkind[a >> 12];
  if (k == MK_L1 || k >= MK_UNC) return 0;
  u32 line = a >> 5;
  if (op == 3) {                  /* IFLUSH: the instruction line invalidated */
    struct cline *s = ic + (line & (k_ic_sets - 1)) * 4;
    for (int w = 0; w < 4; w++) if (s[w].valid && s[w].tag == line) s[w].valid = 0;
    return 0;
  }
  struct cline *s = dc + (line & (k_dc_sets - 1)) * 2;
  if (op == 0) {                  /* PREFETCH: the line filled without a wait */
    int hit;
    lookup (dc, k_dc_sets, 2, a, &hit, 0);
    if (!hit) { u32 h = k == MK_DDR ? k_ddr_line : k_l2_line; port_take (k, now, h); WB_FILL (a, now, h); /* wbuf */ }
    return 0;
  }
  u64 stall = 0;
  for (int w = 0; w < 2; w++)
    if (s[w].valid && s[w].tag == line) {
      if (s[w].dirty) { st_wback++; stall += wbuf_put (k, now, k == MK_DDR ? k_ddr_wb : k_l2_line, WB_FLUSH, line << 5); s[w].dirty = 0; }
      if (op == 1) s[w].valid = 0;    /* FLUSHINV */
    }
  return stall;
}

void tm_cache_op_test (int op, u32 a) { cache_op (op, a, emu_time); }

/* ------------------------------------------------------------------ what each instruction is, for the model */
enum { BR_NONE, BR_COND, BR_JUMP, BR_CALL, BR_JUMPA, BR_CALLA, BR_RTS, BR_RTI, BR_RTX, BR_RTN, BR_RTE, BR_JUMPP,
       BR_CALLP, BR_JUMPPC, BR_CALLPC };
enum { FL_T = 1, FL_B = 2, FL_SYNC = 4, FL_CACHE = 8, FL_CACHE_INC = 16 };
/* any (first): 0 nothing beyond the fetch, 2 only address registers used (use, at byte 8), 1 the rest */
struct tm_dsc { u8 any, br, flags, extra, sreg, pad[3]; u16 use, def_ld, def_mv, cop; s32 off; };
/* register bits: 0..7 P0..P5, SP, FP; 8..11 I0..I3 */
#define RP(n) (1u << (n))
#define RI(n) (1u << (8 + (n)))
#define RSP RP (6)
#define RFP RP (7)

static inline s32 sext (u32 v, int bits) { return (s32) (v << (32 - bits)) >> (32 - bits); }

/* a 16-bit instruction (alone, or in a slot of a multi-issue one) */
static void classify16 (struct tm_dsc *d, u16 w)
{
  if ((w & 0xFF00) == 0x0000) {                          /* ProgCtrl */
    int f = (w >> 4) & 0xf, r = w & 0xf;
    if (f == 1) d->br = r == 0 ? BR_RTS : r == 1 ? BR_RTI : r == 2 ? BR_RTX : r == 3 ? BR_RTN : BR_RTE;
    else if (f == 2 && (r == 3 || r == 4)) d->flags |= FL_SYNC;
    else if (f == 5) { d->br = BR_JUMPP; d->sreg = r & 7; d->use |= RP (r & 7); }
    else if (f == 6) { d->br = BR_CALLP; d->sreg = r & 7; d->use |= RP (r & 7); }
    else if (f == 7) { d->br = BR_CALLPC; d->sreg = r & 7; d->use |= RP (r & 7); }
    else if (f == 8) { d->br = BR_JUMPPC; d->sreg = r & 7; d->use |= RP (r & 7); }
    else if (f == 11) d->use |= RP (r & 7);              /* TESTSET (P) */
  } else if ((w & 0xFFC0) == 0x0240) {                   /* CaCTRL: PREFETCH / FLUSHINV / FLUSH / IFLUSH [P(++)] */
    d->flags |= FL_CACHE | ((w >> 5) & 1 ? FL_CACHE_INC : 0);
    d->cop = (w >> 3) & 3;
    d->sreg = w & 7;
    d->use |= RP (w & 7);
  } else if ((w & 0xFF80) == 0x0100) {                   /* [--SP] = reg / reg = [SP++] */
    int W = (w >> 6) & 1, grp = (w >> 3) & 7, reg = w & 7;
    d->use |= RSP;
    if (!W && grp == 1) d->def_ld |= RP (reg);
    if (!W && grp == 2 && reg < 4) d->def_ld |= RI (reg);
  } else if ((w & 0xFE00) == 0x0400) {                   /* [--SP] = (R7:x, P5:y) / pops */
    int dd = (w >> 8) & 1, p = (w >> 7) & 1, W = (w >> 6) & 1, dr = (w >> 3) & 7, pr = w & 7;
    int n = (dd ? 8 - dr : 0) + (p ? (pr <= 5 ? 6 - pr : 0) : 0);
    d->use |= RSP;
    d->extra = n > 1 ? n - 1 : 0;
    if (!W && p) for (int i = pr; i < 6; i++) d->def_ld |= RP (i);
  } else if ((w & 0xFE00) == 0x0600) {                   /* IF CC dst = src */
    int dg = (w >> 7) & 1, sg = (w >> 6) & 1, dst = (w >> 3) & 7;
    if (dg && !sg) d->def_mv |= RP (dst);
  } else if ((w & 0xF000) == 0x1000) {                   /* IF CC JUMP pcrel (BP) */
    d->br = BR_COND;
    d->flags |= ((w >> 11) & 1 ? FL_T : 0) | ((w >> 10) & 1 ? FL_B : 0);
    d->off = sext (w & 0x3ff, 10) * 2;
  } else if ((w & 0xF000) == 0x2000) {                   /* JUMP.S */
    d->br = BR_JUMP;
    d->off = sext (w & 0xfff, 12) * 2;
  } else if ((w & 0xF000) == 0x3000) {                   /* register move */
    int gd = (w >> 9) & 7, gs = (w >> 6) & 7, dst = (w >> 3) & 7, src = w & 7;
    if (gd == 1 && gs != 1) d->def_mv |= RP (dst);
    if (gd == 2 && dst < 4) d->def_mv |= RI (dst);
    if (gs == 1 && (gd == 1 || gd == 2)) d->use |= RP (src);     /* a pointer copied in the address stage */
  } else if ((w & 0xFE00) == 0x4400) {                   /* PTR2op: Pd -= Ps, Pd = Ps << 2, ... (the address stage) */
    int opc = (w >> 6) & 7, src = (w >> 3) & 7, dst = w & 7;
    d->use |= RP (src);
    if (opc == 0 || opc >= 5) d->use |= RP (dst);
  } else if ((w & 0xF000) == 0x5000) {                   /* COMP3op: Pd = Ps0 + Ps1 (<< 1, << 2) */
    int opc = (w >> 9) & 7;
    if (opc >= 5) d->use |= RP (w & 7) | RP ((w >> 3) & 7);
  } else if ((w & 0xF800) == 0x6800) {                   /* COMPI2opP: P = imm, P += imm */
    if ((w >> 10) & 1) d->use |= RP (w & 7);
  } else if ((w & 0xF000) == 0x8000) {                   /* LDSTpmod: [P ++ P] */
    d->use |= RP (w & 7) | RP ((w >> 3) & 7);
  } else if ((w & 0xFF60) == 0x9E60 || (w & 0xFFF0) == 0x9F60) {   /* dagMODim / dagMODik: I += M (the DAG) */
  } else if ((w & 0xFC00) == 0x9C00) {                   /* dspLDST: [I] */
    d->use |= RI ((w >> 3) & 3);
  } else if ((w & 0xF000) == 0x9000) {                   /* LDST [P] */
    int sz = (w >> 10) & 3, W = (w >> 9) & 1, Z = (w >> 6) & 1, ptr = (w >> 3) & 7, reg = w & 7;
    d->use |= RP (ptr);
    if (!W && sz == 0 && Z) d->def_ld |= RP (reg);
  } else if ((w & 0xFC00) == 0xB800) {                   /* [FP - offset] */
    int grp = (w >> 3) & 1, reg = w & 7, W = (w >> 9) & 1;
    d->use |= RFP;
    if (!W && grp) d->def_ld |= RP (reg);
  } else if ((w & 0xE000) == 0xA000) {                   /* [P + offset] */
    int W = (w >> 12) & 1, op = (w >> 10) & 3, ptr = (w >> 3) & 7, reg = w & 7;
    d->use |= RP (ptr);
    if (!W && op == 3) d->def_ld |= RP (reg);
  }
  /* (R *= R, ALU2op opc 3: its cycles come from GDB's table, core/bfin-sim.c bfin_dly) */
}

/* any instruction: its words (all four for an 8-byte one) and its length */
static void classify (struct tm_dsc *d, const u16 *w, int len)
{
  memset (d, 0, sizeof *d);
  u16 w0 = w[0];
  if (len == 2) { classify16 (d, w0); return; }
  if ((w0 & 0xf800) == 0xd800) {                         /* the Blackfin+ 8-byte forms */
    u32 imm = (u32) w[1] << 16 | w[2];
    if (w0 == 0xde00 && w[3] == 0) { d->br = BR_CALLA; d->off = (s32) imm; }
    else if (w0 == 0xdc00 && w[3] == 0) { d->br = BR_JUMPA; d->off = (s32) imm; }
    else if (w0 == 0xd800) {
      int reg = w[3] & 7, bit6 = (w[3] >> 6) & 1, store = (w[3] >> 9) & 1, width = (w[3] >> 10) & 3;
      if (!store && width == 0 && bit6) d->def_ld |= RP (reg);
    }
    return;
  }
  if ((w0 & 0xFE00) == 0xE200) {                         /* CALL / JUMP.L pcrel24 */
    d->br = (w0 >> 8) & 1 ? BR_CALL : BR_JUMP;
    d->off = sext (((u32) (w0 & 0xff) << 16) | w[1], 24) * 2;
  } else if ((w0 & 0xFC00) == 0xE400) {                  /* [P + imm16] */
    int W = (w0 >> 9) & 1, Z = (w0 >> 8) & 1, sz = (w0 >> 6) & 3, ptr = (w0 >> 3) & 7, reg = w0 & 7;
    d->use |= RP (ptr);
    if (!W && sz == 0 && Z) d->def_ld |= RP (reg);
  } else if ((w0 & 0xFFFE) == 0xE800) {                  /* LINK / UNLINK */
    d->use |= RSP | RFP;
    if (w0 & 1) d->def_ld |= RFP;
  }
  if (len == 8) {                                        /* a multi-issue instruction's two 16-bit slots */
    if (w[2]) classify16 (d, w[2]);
    if (w[3]) classify16 (d, w[3]);
    d->br = BR_NONE;                                     /* (no branch fits a slot) */
  }
}

/* ------------------------------------------------------------------ the branch predictor */
struct bpe { u32 pc, target; u8 valid, ctr, kind; u64 lru; };
static struct bpe *bp;
static u32 bp_ways = 2;
static struct bpe *bp_find (u32 pc)
{
  struct bpe *s = bp + ((pc >> 3) & (k_bp_sets - 1)) * bp_ways;
  for (u32 w = 0; w < bp_ways; w++) if (s[w].valid && s[w].pc == pc) return &s[w];
  return 0;
}
static struct bpe *bp_learn (u32 pc)
{
  struct bpe *s = bp + ((pc >> 3) & (k_bp_sets - 1)) * bp_ways, *v = s;
  for (u32 w = 0; w < bp_ways; w++) if (!s[w].valid || s[w].lru < v->lru) { v = &s[w]; if (!s[w].valid) break; }
  v->valid = 1; v->pc = pc; v->lru = ++lru_clock;
  return v;
}
static u64 branch (const struct tm_dsc *d, u32 pc, int len)
{
  u32 target;
  int taken = 1;
  switch (d->br) {
  case BR_COND: taken = (CCREG != 0) == ((d->flags & FL_T) != 0); target = pc + d->off; break;
  case BR_JUMP: case BR_CALL: target = pc + d->off; break;
  case BR_JUMPA: case BR_CALLA: target = (u32) d->off; break;
  case BR_RTS: target = RETSREG; break;
  case BR_RTI: target = RETIREG & ~1u; break;
  case BR_RTX: target = RETXREG; break;
  case BR_RTN: target = RETNREG; break;
  case BR_RTE: target = RETEREG; break;
  case BR_JUMPP: case BR_CALLP: target = PREG (d->sreg); break;
  case BR_JUMPPC: case BR_CALLPC: target = pc + PREG (d->sreg); break;
  default: return 0;
  }
  st_br++;
  u64 pen = 0;
  struct bpe *e = k_bp ? bp_find (pc) : 0;
  if (d->br == BR_COND) {
    if (e) {
      int pred = e->ctr >= 2;
      if (pred != taken || (taken && e->target != target)) { pen = k_br_miss; st_brmiss++; }
      if (taken) { if (e->ctr < 3) e->ctr++; e->target = target; } else if (e->ctr) e->ctr--;
      e->lru = ++lru_clock;
    } else {
      int pred = (d->flags & FL_B) != 0;                 /* the static rule: (BP) means taken */
      pen = pred == taken ? (taken ? k_br_taken : 0) : k_br_miss;
      if (pred != taken) st_brmiss++;
      st_brstatic++;
      if (k_bp && taken) { e = bp_learn (pc); e->ctr = 2; e->target = target; e->kind = d->br; }
    }
  } else {
    if (e && e->target == target) pen = 0;
    else if (e) { pen = k_br_target; st_brmiss++; e->target = target; }
    else { pen = k_br_taken; st_brstatic++; if (k_bp) { e = bp_learn (pc); e->target = target; e->kind = d->br; e->ctr = 3; } }
    if (e) e->lru = ++lru_clock;
  }
  return pen;
}

/* ------------------------------------------------------------------ the boot ROM's functions, measured (--rom)
 * With --rom the boot ROM's own code runs, and the model counts its cycles like any other code. Each call into the
 * ROM from outside it is timed from its first instruction to its return (interrupts taken meanwhile included), by
 * function, with its third argument (R2: a length, for the memory and string functions) for a fit a + b * R2. The
 * figures (emu.log, "timing: rom") give rom.c's functions their cost when the ROM's code is not there (below). */
struct romstat { u32 fn; u64 n; double sc, sx, sxx, sxc; };
#define ROMSTATS 128
static struct romstat romstats[ROMSTATS];
static struct { u32 fn, ret, sp, r2; u64 t0; int on; } romcall;
static int prev_call, rom_measure;
static u32 prev_pc;
static void rom_track (u32 pc)
{
  int in_rom = (pc >> 19) == (0x04000000 >> 19);
  if (romcall.on) {
    if (pc == romcall.ret && SPREG == romcall.sp) {
      double c = (double) (emu_time - romcall.t0), x = romcall.r2;
      for (int i = 0; i < ROMSTATS; i++)
        if (romstats[i].fn == romcall.fn || !romstats[i].fn) {
          struct romstat *r = &romstats[i];
          r->fn = romcall.fn; r->n++; r->sc += c; r->sx += x; r->sxx += x * x; r->sxc += x * c;
          break;
        }
      romcall.on = 0;
    }
  } else if (in_rom && prev_call && (prev_pc >> 19) != (0x04000000 >> 19)) {
    romcall.on = 1; romcall.fn = pc; romcall.ret = RETSREG; romcall.sp = SPREG; romcall.r2 = DREG (2); romcall.t0 = emu_time;
  }
}
static void rom_report (void)
{
  for (int i = 0; i < ROMSTATS && romstats[i].fn; i++) {
    struct romstat *r = &romstats[i];
    double mx = r->sx / r->n, mc = r->sc / r->n, var = r->sxx / r->n - mx * mx;
    double b = var > 1e-9 ? (r->sxc / r->n - mx * mc) / var : 0, a = mc - b * mx;
    LOG ("timing: rom %08x %10llu calls, %9.1f cycles on average (R2 %.1f on average; fit %.1f + %.3f R2)\n", r->fn,
         (unsigned long long) r->n, mc, mx, a, b);
  }
}

/* rom.c's functions (without --rom) take the cycles the ROM's own code took under the model, measured with --rom
   (the table: ROM address, cycles, cycles per unit of R2 for the length-driven ones) */
struct romcost { u32 fn; float a, b; };
static const struct romcost romcosts[] = {
#include "timing_rom.h"
  { 0, 0, 0 }
};
u64 tm_rom_cost (u32 pc)
{
  for (const struct romcost *r = romcosts; r->fn; r++)
    if (r->fn == pc) {
      double c = r->a + r->b * (double) DREG (2);
      return c > 10 ? (u64) c : 10;
    }
  return 0;
}

/* ------------------------------------------------------------------ one instruction, before it runs */
u64 tm_ready[12];                 /* when each P/I register may be used for an address (the engine's quick path too) */
#define ready tm_ready
u32 tm_iline = ~0u;               /* the fetch line the core is in (the block engine's quick test reads it too) */
u32 tm_next_pc = ~0u;             /* where the instruction before went on to, when it did not branch or loop */
#define iline tm_iline
#define next_pc tm_next_pc
static u64 tm_insns;

static void step (const struct tm_dsc *d, u32 pc, int len)
{
  u64 now = emu_time, t0 = now;
  tm_insns++;
  /* an interrupt's entry (or an exception's): the pipeline refilled */
  if (pc != next_pc && next_pc != ~0u && pc != LTREG (0) && pc != LTREG (1)) {
    u32 ivg = cec.ipend & ~(IVG_EMU_B | IVG_IRPTEN_B);
    for (int i = 5; i < 16; i++) if ((ivg >> i & 1) && cec.evt[i] == pc) { now += k_irq; st_irq++; break; }
  }
  next_pc = d->br ? ~0u : pc + len;
  if (rom_measure) rom_track (pc);
  prev_call = d->br == BR_CALL || d->br == BR_CALLA || d->br == BR_CALLP || d->br == BR_CALLPC;
  prev_pc = pc;
  /* fetch: each new 32-byte line */
  u32 l0 = pc >> 5, l1 = (pc + len - 1) >> 5;
  if (l0 != iline) { u64 s = ifetch (pc, now); now += s; st_stall_i += s; }
  if (l1 != l0) { u64 s = ifetch (pc + len - 1, now); now += s; st_stall_i += s; }
  iline = l1;
  /* an address register not ready */
  if (d->use) {
    u32 u = d->use;
    while (u) {
      int r = __builtin_ctz (u);
      u &= u - 1;
      if (ready[r] > now) { st_stall_reg += ready[r] - now; now = ready[r]; }
    }
  }
  if (d->def_ld) for (u32 u = d->def_ld; u; u &= u - 1) ready[__builtin_ctz (u)] = now + k_pld;
  if (d->def_mv) for (u32 u = d->def_mv; u; u &= u - 1) ready[__builtin_ctz (u)] = now + k_pmv;
  if (d->br) { u64 p = branch (d, pc, len); now += p; st_stall_br += p; }
  if (d->extra) { now += d->extra; st_extra_pp += d->extra; }
  if (d->flags & (FL_SYNC | FL_CACHE)) {
    if (d->flags & FL_SYNC) {         /* SSYNC / CSYNC: the write buffer drains */
      u64 last = 0, arrive = now;   /* (arrive: wbuf) */
      for (u32 i = 0; i < k_wb_depth; i++) if (wb_done[i] > last) last = wb_done[i];
      if (last > now) { st_stall_wb += last - now; now = last; }
      if (__builtin_expect (wb_on, 0)) { u64 w = wb_sync (pc, mem_read16 (pc) == 0x0024, arrive, now); st_stall_wb += w; now += w; }   /* wbuf */
    } else now += cache_op (d->cop, PREG (d->sreg), now);
  }
  if (__builtin_expect (wb_on, 0) && wb_watch_pc (pc)) wb_pc (pc, now);   /* wbuf: the scheduler's restore */
  if (now != t0) emu_time = now;
}

/* the block engine (core/bfin-fast.c): an instruction's description, made when its block is made */
void tm_classify (void *dsc, u32 pc, const u16 *words, int len)
{
  u16 w[4] = { words[0], words[1], words[2], words[3] };
  if (len == 8 && (w[0] & 0xf800) == 0xd800)             /* the uncached 8-byte forms keep only their first word */
    for (int i = 1; i < 4; i++) w[i] = mem_read16 (pc + 2 * i);
  struct tm_dsc *d = dsc;
  classify (d, w, len);
  /* anything for the model to do beyond the fetch (the engine's quick path, core/bfin-fast.c, skips the rest);
     a register defined must be recorded, and the ROM's own code is watched for its calls' returns */
  d->any = d->br || d->flags || d->extra || d->def_ld || d->def_mv || (pc >> 19) == (0x04000000 >> 19) ? 1 : d->use ? 2 : 0;
  if (__builtin_expect (wb_on, 0) && wb_watch_pc (pc)) d->any = 1;   /* wbuf: the watched PCs always come through step */
}
size_t tm_dsc_size (void) { return sizeof (struct tm_dsc); }
void tm_step_dsc (const void *dsc, u32 pc, int len) { step ((const struct tm_dsc *) dsc, pc, len); }

/* the plain path (src/emu.c's run loop): one instruction at pc */
void tm_step_plain (u32 pc)
{
  u16 w[4] = { mem_read16 (pc), 0, 0, 0 };
  int len = 2;
  if ((w[0] & 0xc000) == 0xc000) {
    w[1] = mem_read16 (pc + 2);
    len = (w[0] & 0xf800) == 0xd800 ? 8 : (w[0] & 0x0800) && (w[0] & 0xe800) != 0xe800 ? 8 : 4;
    if (len == 8) { w[2] = mem_read16 (pc + 4); w[3] = mem_read16 (pc + 6); }
  }
  struct tm_dsc d;
  classify (&d, w, len);
  step (&d, pc, len);
}

/* GDB's fixed delays the model replaces (core/bfin-sim.c, bfin_dly) */
extern u32 bfin_dly[];
enum { DLY_RET, DLY_JUMPP, DLY_BR_BT, DLY_BR_BN, DLY_BR_NT, DLY_BR_NN, DLY_UJUMP, DLY_CALLA, DLY_ABS, DLY_MUL,
       DLY_PUSHM, DLY_POPM, DLY_N };

void tm_cpu_init (void)
{
  k_bp = (u32) P ("bp"); k_bp_sets = (u32) P ("bp_sets"); k_br_taken = (u32) P ("br_taken"); k_br_miss = (u32) P ("br_miss");
  k_br_target = (u32) P ("br_target_miss"); k_mul32 = (u32) P ("mul32"); k_pld = (u32) P ("p_load_lat");
  k_pmv = (u32) P ("p_move_lat"); k_ic_sets = (u32) P ("ic_sets"); k_dc_sets = (u32) P ("dc_sets");
  k_ddr_first = (u32) P ("ddr_first"); k_ddr_line = (u32) P ("ddr_line"); k_ddr_wr = (u32) P ("ddr_wr");
  k_ddr_wb = (u32) P ("ddr_wb"); k_ddr_unc = (u32) P ("ddr_unc_rd"); k_l2_first = (u32) P ("l2_first");
  k_l2_line = (u32) P ("l2_line"); k_l2_wr = (u32) P ("l2_wr"); k_wb_depth = (u32) P ("wb_depth");
  k_mmr_rd = (u32) P ("mmr_rd"); k_mmr_wr = (u32) P ("mmr_wr"); k_cmmr_rd = (u32) P ("cmmr_rd"); k_irq = (u32) P ("irq");
  if (k_wb_depth < 1) k_wb_depth = 1;
  if (k_wb_depth > 64) k_wb_depth = 64;
  ic = calloc (k_ic_sets * 4, sizeof *ic);
  dc = calloc (k_dc_sets * 2, sizeof *dc);
  bp = calloc (k_bp_sets * bp_ways, sizeof *bp);
  if (!mkind) tm_cpu_page (0, 0);
  wb_init ();   /* wbuf */
  { extern int emu_rom_real; rom_measure = emu_rom_real; }
  /* every branch's own cost comes from the predictor: the instruction itself one cycle */
  for (int i = DLY_RET; i <= DLY_ABS; i++) bfin_dly[i] = 1;
  bfin_dly[DLY_MUL] = k_mul32;
  bfin_dly[DLY_PUSHM] = bfin_dly[DLY_POPM] = 1;     /* a cycle a register: the rest in the description */
  for (int i = 0; cp[i].name; i++) LOG ("timing: cpu %s = %g (%s)\n", cp[i].name, cp[i].v, cp[i].what);
}

void tm_cpu_report (void)
{
  rom_report ();
  LOG ("timing: cpu: %llu instructions seen; fetch: %llu lines from L2/ROM/DDR, %llu missed (%.3f s of stalls)\n",
       (unsigned long long) tm_insns, (unsigned long long) st_ifetch, (unsigned long long) st_imiss, st_stall_i / 4e8);
  LOG ("timing: cpu: data: %llu accesses outside L1, %llu read misses, %llu write misses, %llu lines written back, %llu uncached, %llu system registers (%.3f s of stalls)\n",
       (unsigned long long) st_dacc, (unsigned long long) st_dmiss, (unsigned long long) st_dwmiss,
       (unsigned long long) st_wback, (unsigned long long) st_unc, (unsigned long long) st_mmr, st_stall_d / 4e8);
  LOG ("timing: cpu: branches: %llu, %llu by the static rule, %llu guessed wrong (%.3f s); address registers waited %.3f s; push/pop %.3f s; syncs %.3f s; %llu interrupts entered\n",
       (unsigned long long) st_br, (unsigned long long) st_brstatic, (unsigned long long) st_brmiss, st_stall_br / 4e8,
       st_stall_reg / 4e8, st_extra_pp / 4e8, st_stall_wb / 4e8, (unsigned long long) st_irq);
}
