/* open-field emulator: the stores that leave the core (--wbuf, with --timing unit or --timing cpu).
 *
 * What it is for. On the unit a core can stop for good inside the scheduler's restore of a task, and the one cure
 * known is a CSYNC/SSYNC in a synth engine (research/reports/2026-11-30/watchdog.md). The leading reading is that the
 * main-memory side stops completing. This file follows every store that leaves the core for DDR, L2 or a system
 * register, through buffers of the shape ADI's books give, and COUNTS what stands in them at the moments that matter:
 * each interrupt's entry (by system source), each restore of a task, each SSYNC/CSYNC (by PC) and each event another
 * model signals with wb_note_event (the eMMC's IDMAC starting or ending a transfer). It finds no hang by itself: the
 * books describe none. It gives numbers to compare a build that freezes on the unit with one that does not, and a
 * switch (--wbuf-stall, a GUESS) that stops the run when a chosen condition is met.
 *
 * BOOK: the Blackfin+ Programming Reference 82-100123-01 rev 1.0 (PRM) and the ADSP-BF70x Hardware Reference rev 1.0
 * (HRM), the books' own page numbers. GUESS: ours, exposed as a parameter (--wbuf-p NAME=VALUE).
 *
 *  BOOK PRM 7-25: a store "is considered complete as soon as it executes, even though many cycles may elapse before
 *       the data is actually written". PRM 4-46/4-47: a write to slow memory is "single cycle, being immediately
 *       transferred to the write buffer". So a store never waits here, but for a full buffer.
 *  BOOK PRM 7-35..7-37: every store goes through the Read/Write buffer: an entry is eight aligned bytes; stores into
 *       the same eight bytes gather into one entry; an uncached system store drains to the "system gasket".
 *       PRM 7-42: cacheable traffic uses the Fill/Victim buffer instead: an entry is an address and a 32-byte line; a
 *       modified line put out of the cache (by a fill in a full set, or by FLUSH/FLUSHINV) is read from L1 into it
 *       and forwarded to system memory. Either buffer "can stall the L1 memory pipeline if buffers are not
 *       available" (and PRM 9-31: the performance monitor counts "Stall due to Write Buffer unavailable" and "Stall
 *       due to Fill Buffer Unavailable").
 *       THE BOOKS GIVE NO DEPTH for either buffer. rw_depth and fv_depth are GUESSES.
 *  BOOK PRM 7-10, 7-42: write-back mode: a store that hits only dirties the line; a store that misses fills the line
 *       first; nothing goes to memory until the line is replaced or flushed. Write-through: every store goes out at once.
 *  BOOK PRM 7-26: weak ordering: "the memory system is allowed to prioritize reads over writes ... a write that is
 *       queued anywhere in the pipeline, but not completed, may be deferred by a subsequent read". Here (rd_prio): a
 *       line fill or an uncached read takes the memory's port before buffered writes that have not started.
 *  BOOK PRM 7-29, 8-158: CSYNC waits for the core's own operations and the store buffer between the core and L1.
 *       SSYNC does the same and also "flushes any write buffers between the L1 memory and the system domain and
 *       generates a sync request to the system that requires acknowledgement before SSYNC completes". STI IDLE does an
 *       implicit SSYNC. So here SSYNC waits until every buffer is empty, plus the acknowledgement (ssync_ack: the book
 *       gives no time, a GUESS); CSYNC does not wait for the system side (csync_sys = 0; 1 makes it wait like SSYNC).
 *  BOOK PRM 3-10 (SYSCFG bit 9, MPWEN) and 7-30/7-38: system registers are strongly ordered and go through their own
 *       master, one transaction at a time; with MPWEN clear "the processor waits for each response before allowing a
 *       new write to go into the system"; set, consecutive writes are posted. The posted depth is a GUESS (mmr_posted).
 *  BOOK HRM 2-8..2-13: the system crossbar. The core's memory port is master "DSP MEM" (23), its register port "DSP
 *       MMR" (24), the eMMC host's DMA is master MSI (25, on mini-crossbar SCB2 with DMA6-9, 12, 13). Reads and
 *       writes have separate channels. Each master has a 4-bit read and a write priority (QoS); the higher wins, equal
 *       ones are served least-recently-granted. Here (dma_slow, a GUESS): while an IDMAC transfer is open the core's
 *       writes to DDR take dma_slow times as long (2: every second grant).
 *  BOOK HRM 12-6, 12-7: the DDR controller buffers four write and four read commands and 32 beats of write data; it
 *       answers a write as soon as the last burst is scheduled; the data may stand up to 64 clocks behind a refresh.
 *       It answers with an ERROR (not a wait) when the memory is in self-refresh or power-down. Not modelled apart:
 *       the drain times below stand for the whole way.
 *  GUESS: the drain times. They are src/timing_cpu.c's own (ddr_wb, ddr_wr, l2_wr, mmr_wr ...: calibrated on the unit
 *       as costs, not measured as buffer times), handed over with each store.
 *
 * The hooks (few, each marked "wbuf"): src/timing_cpu.c (the stores, the fills, the syncs, the watched PCs),
 * src/emu.c (the option, the self-test, an interrupt's entry), src/timing.c (the report). With --wbuf off nothing here
 * runs and nothing is printed. --wbuf-observe: count only, the clock is not touched (the run is then the same run as
 * with --timing unit alone).
 */
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "emu.h"

int wb_on;                        /* --wbuf */
int wb_standin = 1;               /* src/timing.c's stand-in for the IDMAC's events (the parameter emmc_standin) */
static int wb_cost = 1;           /* 0 with --wbuf-observe */

/* ------------------------------------------------------------------ parameters */
static struct { const char *name; double v; const char *src, *what; } wp[] = {
  { "rw_depth", 8, "GUESS (PRM 7-35 gives no depth)", "the Read/Write buffer: entries of eight bytes (uncached and write-through stores)" },
  { "fv_depth", 2, "GUESS (PRM 7-42 gives no depth)", "the Fill/Victim buffer: lines on their way out (dirty lines replaced or flushed)" },
  { "mmr_posted", 4, "GUESS (PRM 3-10 gives no depth)", "posted system-register writes outstanding with SYSCFG.MPWEN set (clear: one, BOOK)" },
  { "rd_prio", 1, "BOOK PRM 7-26", "1: a fill or uncached read goes before buffered writes that have not started" },
  { "csync_sys", 0, "BOOK PRM 7-29, 8-158", "0: CSYNC does not wait for the system-side buffers; 1: it waits as SSYNC does" },
  { "ssync_ack", 8, "GUESS (PRM 7-29: an acknowledgement, no time given)", "SSYNC: cycles for the system's acknowledgement (two SCLK)" },
  { "dma_slow", 2, "GUESS (HRM 2-12: equal priorities, least recently granted)", "while an IDMAC transfer is open, a DDR write of the core takes this many times as long" },
  { "emmc_standin", 1, "a STAND-IN (src/timing.c, tm_emmc)", "1: the time model's eMMC busy time is signalled as the IDMAC's window; 0 once a real eMMC host calls wb_note_event" },
  { "restore_pc", 0x8c04f1ac, "the firmware (OS 1.7.3)", "the scheduler's restore of a task: its entry" },
  { "restore_lo", 0x8c04f256, "the firmware (OS 1.7.3)", "the restore's loads of the loop registers: the first" },
  { "restore_hi", 0x8c04f276, "the firmware (OS 1.7.3)", "the restore's loads of the loop registers: the last" },
  { 0, 0, 0, 0 }
};
static double WP (const char *n)
{
  for (int i = 0; wp[i].name; i++) if (!strcmp (wp[i].name, n)) return wp[i].v;
  fprintf (stderr, "wbuf: no parameter %s\n", n); exit (2);
}
static int wp_set (const char *spec)
{
  char n[64]; const char *eq = strchr (spec, '=');
  if (!eq || eq - spec >= (long) sizeof n) return -1;
  memcpy (n, spec, eq - spec); n[eq - spec] = 0;
  for (int i = 0; wp[i].name; i++) if (!strcmp (wp[i].name, n)) { wp[i].v = strtod (eq + 1, 0); return 0; }
  return -1;
}
static u32 k_rw, k_fv, k_mmrp, k_rdprio, k_csync_sys, k_ack, k_restore, k_rlo, k_rhi;
static double k_dma_slow;

/* ------------------------------------------------------------------ the buffers */
enum { Q_RW, Q_FV, Q_MMR, NQ };
enum { PT_DDR, PT_L2, PT_MMR, PT_OTHER, NPT };
/* what a store is (src/timing_cpu.c's hooks say it) */
enum { WB_UNC = 0, WB_WT, WB_VICTIM, WB_FLUSH, WB_MMR, NCLS };
static const char *cls_name[NCLS] = { "uncached store", "write-through store", "dirty line replaced", "dirty line flushed", "system register write" };
static const char *q_name[NQ] = { "Read/Write buffer", "Fill/Victim buffer", "system-register port" };
static const char *pt_name[NPT] = { "DDR", "L2", "system registers", "other" };
#define ENT_MAX 64
struct ent { u32 addr, hold; u8 q, port, cls, started; u64 t_in, t_start, t_done; };
struct wstate {
  struct ent e[ENT_MAX]; int n;   /* in arrival order */
  u64 port_free[NPT];
  int nq[NQ], nddr, nddr_victim;
  int dma;                        /* an IDMAC transfer is open */
  u64 dma_t;
};
static struct wstate W;
static u64 occ_t;                 /* the occupancy's time-weighted histograms: up to when they are counted */
#define HN 34
static u64 h_all[HN], h_ddr[HN], h_put[HN];
static int deep_all, deep_ddr, deep_q[NQ];
static u64 n_put[NCLS], n_port[NPT], n_gather, n_full[NQ], full_cycles[NQ], n_over, n_fill[NPT], n_defer, defer_cycles;
static u64 age_max[NPT], age_sum[NPT], age_n[NPT];

static inline int port_of_addr (u32 a)
{
  return (a >> 29) == 4 ? PT_DDR : (a >> 20) == 0x080 ? PT_L2 : (a >> 28) == 2 ? PT_MMR : PT_OTHER;
}
static void occ_to (u64 t)
{
  if (t <= occ_t) return;
  h_all[W.n < HN ? W.n : HN - 1] += t - occ_t;
  h_ddr[W.nddr < HN ? W.nddr : HN - 1] += t - occ_t;
  occ_t = t;
}

/* ---- the conditions: counted always; --wbuf-stall NAME[:K][@SECONDS] makes one stop the run (a GUESS, an experiment) */
enum { C_IRQ, C_IRQSID, C_RESTORE, C_DMASTART, C_DMAPUT, C_AGE, C_X220, C_X220DMA, C_FULL, NCOND };
static const struct { const char *name, *what; } cond_def[NCOND] = {
  { "irq", "an interrupt's entry with K or more DDR stores pending" },
  { "irqsid", "the same, for the system source given (--wbuf-stall irq72:K)" },
  { "restore", "the scheduler's restore (its entry or a loop register's load) with K or more DDR stores pending" },
  { "dmastart", "an IDMAC transfer starts with K or more DDR stores pending" },
  { "dmaput", "a DDR store enters a buffer while an IDMAC transfer is open, K or more then pending" },
  { "age", "a DDR store stood in a buffer for K cycles or more" },
  { "x220", "the classic 05000220 pattern (BF54x sheet; not on the BF70x sheet): a core access to L2 while a dirty line's write-back to DDR is pending" },
  { "x220dma", "the same while an IDMAC transfer is open" },
  { "full", "a store waited K cycles or more for room in a full buffer" },
};
static struct { u64 n, first, last; u32 first_pc; } cond[NCOND];
static int stall_cond = -1, stall_sid = -1, wb_stopped;
static u64 stall_k = 1, stall_after;
static u64 cond_k[NCOND] = { 1, 1, 1, 1, 1, 400, 1, 1, 1 };   /* the thresholds the counts use */
static void cond_hit (int c, u64 now, u64 value, const char *detail)
{
  if (value < cond_k[c]) return;
  if (!cond[c].n++) { cond[c].first = now; cond[c].first_pc = PCREG; }
  cond[c].last = now;
  if (c == stall_cond && now >= stall_after && !wb_stopped) {
    wb_stopped = 1;
    emu_stop ("wbuf: the EXPERIMENT --wbuf-stall %s (a GUESS, no hang of the books): %s; %llu (threshold %llu); %d DDR stores pending, %d in all, IDMAC %s; PC %08x",
              cond_def[c].name, detail ? detail : cond_def[c].what, (unsigned long long) value,
              (unsigned long long) cond_k[c], W.nddr, W.n, W.dma ? "open" : "closed", PCREG);
  }
}

/* an entry's time on its port, from its start */
static inline u64 hold_of (const struct ent *e)
{
  return e->port == PT_DDR && W.dma ? (u64) ((double) e->hold * k_dma_slow + 0.5) : e->hold;
}
/* the first entry of a port (they leave a port in the order they came) */
static struct ent *head_of (int port)
{
  for (int i = 0; i < W.n; i++) if (W.e[i].port == port) return &W.e[i];
  return 0;
}
/* when the next entry is done, were nothing else to come (~0: none). Starts no entry */
static u64 next_done (void)
{
  u64 best = ~0ull;
  for (int p = 0; p < NPT; p++) {
    struct ent *e = head_of (p);
    if (!e) continue;
    u64 d = e->started ? e->t_done : (e->t_in > W.port_free[p] ? e->t_in : W.port_free[p]) + hold_of (e);
    if (d < best) best = d;
  }
  return best;
}
static void ent_remove (struct ent *e, int stats)
{
  if (stats) {
    u64 age = e->t_done - e->t_in;
    age_sum[e->port] += age; age_n[e->port]++;
    if (age > age_max[e->port]) age_max[e->port] = age;
    if (e->port == PT_DDR) cond_hit (C_AGE, e->t_done, age, 0);
  }
  W.nq[e->q]--;
  if (e->port == PT_DDR) { W.nddr--; if (e->cls == WB_VICTIM || e->cls == WB_FLUSH) W.nddr_victim--; }
  memmove (e, e + 1, (size_t) ((char *) &W.e[W.n] - (char *) (e + 1)));
  W.n--;
}
/* bring the buffers to time now: entries start when their port is free and leave when their time is up */
static void advance (u64 now, int stats)
{
  for (;;) {
    struct ent *first = 0;
    for (int p = 0; p < NPT; p++) {
      struct ent *e = head_of (p);
      if (!e) continue;
      if (!e->started) {
        u64 s = e->t_in > W.port_free[p] ? e->t_in : W.port_free[p];
        if (s > now) continue;
        e->started = 1; e->t_start = s; e->t_done = s + hold_of (e);
      }
      if (e->t_done <= now && (!first || e->t_done < first->t_done)) first = e;
    }
    if (!first) break;
    if (stats) occ_to (first->t_done);
    if (first->t_done > W.port_free[first->port]) W.port_free[first->port] = first->t_done;
    ent_remove (first, stats);
  }
  if (stats) occ_to (now);
}
/* when everything now in the buffers has left (a copy is drained: the buffers stay as they are) */
static u64 drained_at (u64 now)
{
  struct wstate keep = W;
  u64 t = now;
  while (W.n) { u64 d = next_done (); if (d == ~0ull) break; if (d > t) t = d; advance (t, 0); }
  W = keep;
  return t;
}

/* ------------------------------------------------------------------ the counts at the moments that matter */
struct at { u64 n, nz, sum_ddr, nz_victim, sum_all, nz_all, nz_dma; u32 max_ddr, max_all; };
static void at_note (struct at *a)
{
  a->n++;
  if (W.nddr) { a->nz++; a->sum_ddr += W.nddr; if ((u32) W.nddr > a->max_ddr) a->max_ddr = W.nddr; }
  if (W.nddr_victim) a->nz_victim++;
  if (W.n) { a->nz_all++; a->sum_all += W.n; if ((u32) W.n > a->max_all) a->max_all = W.n; }
  if (W.dma) a->nz_dma++;
}
static struct at at_ivg[16], at_sid[256], at_restore_entry, at_restore_loads;
/* by PC: the syncs, and where interrupts found DDR stores pending */
struct bypc { u32 pc; u8 kind; struct at a; u64 wait, wait_max; };
#define NPC 512
static struct bypc syncs[NPC];
static struct bypc *bypc_get (struct bypc *t, u32 pc, int kind)
{
  u32 h = (pc * 2654435761u) >> 23;
  for (int i = 0; i < NPC; i++) {
    struct bypc *b = &t[(h + i) & (NPC - 1)];
    if (b->pc == pc && b->kind == kind) return b;
    if (!b->pc) { b->pc = pc; b->kind = kind; return b; }
  }
  return 0;
}
#define NEV 24
static struct { char what[64]; struct at a; } evs[NEV];
static u64 dma_windows, dma_cycles, dma_longest;

/* ------------------------------------------------------------------ the hooks */
/* a store leaves the core at `now`: cls WB_*, addr where it goes (a victim: the line's own address), hold its cycles
   on the port. Answers the cycles the core waits for room (0 when counting only) */
u64 wb_put (int cls, u32 addr, u64 now, u32 hold)
{
  int q = cls == WB_MMR ? Q_MMR : cls == WB_VICTIM || cls == WB_FLUSH ? Q_FV : Q_RW;
  int port = port_of_addr (addr);
  u64 t = now;
  advance (now, 1);
  n_put[cls]++; n_port[port]++;
  if (q == Q_RW)                                          /* BOOK PRM 7-36, 7-37: the same eight bytes gather */
    for (int i = 0; i < W.n; i++)
      if (W.e[i].q == Q_RW && (!W.e[i].started || W.e[i].t_start >= now) && (W.e[i].addr >> 3) == (addr >> 3)) { n_gather++; return 0; }
  u32 depth = q == Q_RW ? k_rw : q == Q_FV ? k_fv : (SYSCFGREG & 0x200) ? k_mmrp : 1;
  if ((u32) W.nq[q] >= depth) {
    /* full: BOOK PRM 7-42, 9-31, the L1 pipeline stalls until an entry of this buffer has left */
    struct wstate keep = W;
    while ((u32) W.nq[q] >= depth) { u64 d = next_done (); if (d == ~0ull) break; if (d > t) t = d; advance (t, 0); }
    n_full[q]++; full_cycles[q] += t - now;
    if (q != Q_MMR) cond_hit (C_FULL, now, t - now, q_name[q]);
    if (wb_cost) { W = keep; advance (t, 1); }            /* the core waits: the clock moves on (the caller adds it) */
    else { W = keep; t = now; if (W.n >= ENT_MAX - 1) { n_over++; return 0; } }   /* counting only: it is let in */
  }
  if (W.n >= ENT_MAX) { n_over++; return wb_cost ? t - now : 0; }
  struct ent *e = &W.e[W.n];
  memset (e, 0, sizeof *e);
  e->addr = addr; e->hold = hold ? hold : 1; e->q = q; e->port = port; e->cls = cls; e->t_in = t;
  occ_to (t);
  W.n++; W.nq[q]++;
  if (port == PT_DDR) { W.nddr++; if (cls == WB_VICTIM || cls == WB_FLUSH) W.nddr_victim++; }
  if (W.n > deep_all) deep_all = W.n;
  if (W.nddr > deep_ddr) deep_ddr = W.nddr;
  if (W.nq[q] > deep_q[q]) deep_q[q] = W.nq[q];
  h_put[W.n < HN ? W.n : HN - 1]++;
  if (port == PT_DDR && W.dma) cond_hit (C_DMAPUT, t, W.nddr, 0);
  if (port == PT_L2 && W.nddr_victim) { cond_hit (C_X220, t, 1, 0); if (W.dma) cond_hit (C_X220DMA, t, 1, 0); }
  return wb_cost ? t - now : 0;
}
/* a read of the core takes a memory's port at `now` for `hold` cycles (a line fill, an uncached read) */
void wb_fill (u32 addr, u64 now, u32 hold)
{
  int port = port_of_addr (addr);
  advance (now, 1);
  n_fill[port]++;
  if (port == PT_L2 && W.nddr_victim) { cond_hit (C_X220, now, 1, 0); if (W.dma) cond_hit (C_X220DMA, now, 1, 0); }
  if (!k_rdprio) return;
  struct ent *e = head_of (port);
  u64 s = now > W.port_free[port] ? now : W.port_free[port];
  if (e && e->started && e->t_done > s) s = e->t_done;    /* a write under way is not cut */
  /* BOOK PRM 7-26: the writes that have not started stand back for the read */
  for (int i = 0; i < W.n; i++) if (W.e[i].port == port && !W.e[i].started) { n_defer++; defer_cycles += hold; break; }
  W.port_free[port] = s + hold;
}
/* SSYNC (ssync 1) or CSYNC at pc. It came at `arrive` (what stands in the buffers then is counted); `now` is the time
   after the timing model's own wait (src/timing_cpu.c lets both syncs wait for its write ring). Answers the cycles it
   waits here beyond that */
u64 wb_sync (u32 pc, int ssync, u64 arrive, u64 now)
{
  advance (arrive, 1);
  struct bypc *b = bypc_get (syncs, pc, ssync);
  u64 wait = 0;
  if (b) at_note (&b->a);
  advance (now, 1);
  if (ssync || k_csync_sys) {
    /* BOOK PRM 7-29, 8-158: every write buffer between L1 and the system is emptied, and the system acknowledges */
    u64 t = drained_at (now) + (ssync ? k_ack : 0);
    wait = t - now;
    if (wb_cost) advance (t, 1);
  }
  if (b) { b->wait += wait; if (wait > b->wait_max) b->wait_max = wait; }
  return wb_cost ? wait : 0;
}
/* an interrupt's (or exception's) entry: ivg the level, oldpc where it cut in */
void wb_irq_entry (int ivg, u32 oldpc)
{
  (void) oldpc;
  advance (emu_time, 1);
  if (ivg < 0 || ivg > 15) return;
  at_note (&at_ivg[ivg]);
  cond_hit (C_IRQ, emu_time, W.nddr, 0);
  if (ivg == 11 && cec.sid < 256) {
    at_note (&at_sid[cec.sid]);
    if ((int) cec.sid == stall_sid) cond_hit (C_IRQSID, emu_time, W.nddr, 0);
  }
}
/* the watched PCs (src/timing_cpu.c calls for the restore's range only) */
int wb_watch_pc (u32 pc) { return pc == k_restore || (pc >= k_rlo && pc <= k_rhi); }
void wb_pc (u32 pc, u64 now)
{
  advance (now, 1);
  if (pc == k_restore) at_note (&at_restore_entry);
  else if (pc == k_rlo) at_note (&at_restore_loads);
  else return;
  cond_hit (C_RESTORE, now, W.nddr, pc == k_restore ? "the restore's entry" : "the restore's loads of the loop registers");
}
/* another model's event (the eMMC host: "idmac start ...", "idmac end ..."): counted by its text. A text with "start"
   or "begin" opens the IDMAC's window, one with "end", "done" or "stop" closes it. A no-op with --wbuf off */
void wb_note_event (const char *what)
{
  if (!wb_on || !what) return;
  u64 now = emu_time;
  advance (now, 1);
  for (int i = 0; i < NEV; i++) {
    if (!evs[i].what[0]) snprintf (evs[i].what, sizeof evs[i].what, "%s", what);
    if (!strncmp (evs[i].what, what, sizeof evs[i].what - 1)) { at_note (&evs[i].a); break; }
  }
  if (strstr (what, "start") || strstr (what, "begin")) {
    cond_hit (C_DMASTART, now, W.nddr, 0);
    if (!W.dma) { W.dma = 1; W.dma_t = now; dma_windows++; }
  } else if (strstr (what, "end") || strstr (what, "done") || strstr (what, "stop")) {
    if (W.dma) { u64 d = now - W.dma_t; dma_cycles += d; if (d > dma_longest) dma_longest = d; W.dma = 0; }
  }
}

/* ------------------------------------------------------------------ options, the start, the report */
int wb_option (int argc, char **argv, int *i)
{
  const char *o = argv[*i];
  if (!strcmp (o, "--wbuf") || !strcmp (o, "--wbuf-observe")) {
    int timed = 0;
    for (int k = 1; k + 1 < argc; k++) if (!strcmp (argv[k], "--timing") && (!strcmp (argv[k + 1], "unit") || !strcmp (argv[k + 1], "cpu"))) timed = 1;
    if (!timed) { fprintf (stderr, "%s needs --timing unit (or --timing cpu): the stores come from the cache model\n", o); exit (2); }
    wb_on = 1;
    if (o[6]) wb_cost = 0;
    return 1;
  }
  if (!strcmp (o, "--wbuf-p") && *i + 1 < argc) {
    if (wp_set (argv[++*i])) {
      fprintf (stderr, "--wbuf-p NAME=VALUE: no such parameter (%s). They are:\n", argv[*i]);
      for (int k = 0; wp[k].name; k++) fprintf (stderr, "  %-11s %-10g %s [%s]\n", wp[k].name, wp[k].v, wp[k].what, wp[k].src);
      exit (2);
    }
    return 1;
  }
  if (!strcmp (o, "--wbuf-stall") && *i + 1 < argc) {
    /* NAME[:K][@SECONDS], NAME one of the conditions (irq72 for one system source). A GUESS: an experiment */
    char n[32]; const char *s = argv[++*i]; size_t l = strcspn (s, ":@");
    if (l >= sizeof n) l = sizeof n - 1;
    memcpy (n, s, l); n[l] = 0;
    if (!strncmp (n, "irq", 3) && n[3]) { stall_sid = atoi (n + 3); stall_cond = C_IRQSID; }
    else for (int c = 0; c < NCOND; c++) if (c != C_IRQSID && !strcmp (n, cond_def[c].name)) stall_cond = c;
    if (stall_cond < 0) {
      fprintf (stderr, "--wbuf-stall NAME[:K][@SECONDS]: no such condition (%s). They are:\n", n);
      for (int c = 0; c < NCOND; c++) fprintf (stderr, "  %-9s %s\n", c == C_IRQSID ? "irqN" : cond_def[c].name, cond_def[c].what);
      exit (2);
    }
    const char *k = strchr (s, ':'), *a = strchr (s, '@');
    if (k) cond_k[stall_cond] = stall_k = strtoull (k + 1, 0, 0);
    if (a) stall_after = (u64) (strtod (a + 1, 0) * (double) CCLK_HZ);
    return 1;
  }
  return 0;
}

void wb_init (void)
{
  k_rw = (u32) WP ("rw_depth"); k_fv = (u32) WP ("fv_depth"); k_mmrp = (u32) WP ("mmr_posted");
  k_rdprio = (u32) WP ("rd_prio"); k_csync_sys = (u32) WP ("csync_sys"); k_ack = (u32) WP ("ssync_ack");
  k_dma_slow = WP ("dma_slow"); k_restore = (u32) WP ("restore_pc"); k_rlo = (u32) WP ("restore_lo"); k_rhi = (u32) WP ("restore_hi");
  if (k_rw < 1) k_rw = 1; if (k_fv < 1) k_fv = 1; if (k_mmrp < 1) k_mmrp = 1;
  if (k_rw > 24) k_rw = 24; if (k_fv > 16) k_fv = 16; if (k_mmrp > 16) k_mmrp = 16;
  if (k_dma_slow < 1) k_dma_slow = 1;
  wb_standin = WP ("emmc_standin") != 0;
  memset (&W, 0, sizeof W);
  occ_t = emu_time;
  if (!wb_on) return;
  LOG ("wbuf: on (%s)\n", wb_cost ? "a full buffer and SSYNC cost their wait" : "counting only: the clock is not touched");
  for (int i = 0; wp[i].name; i++) {
    if (!strncmp (wp[i].name, "restore", 7)) LOG ("wbuf: %s = %08x (%s) [%s]\n", wp[i].name, (u32) wp[i].v, wp[i].what, wp[i].src);
    else LOG ("wbuf: %s = %g (%s) [%s]\n", wp[i].name, wp[i].v, wp[i].what, wp[i].src);
  }
  if (stall_cond >= 0) LOG ("wbuf: EXPERIMENT (a GUESS): the run stops at: %s, K = %llu, not before %.3f s\n", cond_def[stall_cond].what,
                            (unsigned long long) stall_k, (double) stall_after / CCLK_HZ);
}

static void at_line (FILE *f, const char *name, const struct at *a)
{
  fprintf (f, "%-44s %10llu  DDR pending at %9llu (%6.2f %%), mean %.2f max %u; a dirty line among them %9llu; any store %9llu, max %u; IDMAC open %llu\n",
           name, (unsigned long long) a->n, (unsigned long long) a->nz, a->n ? 100.0 * a->nz / a->n : 0.0,
           a->nz ? (double) a->sum_ddr / a->nz : 0.0, a->max_ddr, (unsigned long long) a->nz_victim,
           (unsigned long long) a->nz_all, a->max_all, (unsigned long long) a->nz_dma);
}
static int by_n (const void *a, const void *b)
{
  const struct bypc *x = a, *y = b;
  return x->a.n < y->a.n ? 1 : x->a.n > y->a.n ? -1 : x->pc < y->pc ? -1 : x->pc > y->pc;
}
void wb_report (void)
{
  if (!wb_on) return;
  u64 now = emu_time;
  advance (now, 1);
  u64 puts = 0, total = 0;
  for (int c = 0; c < NCLS; c++) puts += n_put[c];
  for (int i = 0; i < HN; i++) total += h_all[i];
  u64 irq_n = 0, irq_nz = 0, sy_n = 0, sy_nz = 0, sy_wait = 0;
  for (int i = 0; i < 16; i++) { irq_n += at_ivg[i].n; irq_nz += at_ivg[i].nz; }
  for (int i = 0; i < NPC; i++) if (syncs[i].pc) { sy_n += syncs[i].a.n; sy_nz += syncs[i].a.nz; sy_wait += syncs[i].wait; }
  LOG ("wbuf: %llu stores left the core (%llu to DDR, %llu to L2, %llu to system registers); deepest %d (DDR %d); DDR pending at %llu of %llu interrupt entries (source 72: %llu of %llu), at %llu of %llu restores, at %llu of %llu syncs (%.6f s waited); full-buffer waits %llu; events %llu IDMAC windows; see wbuf.txt\n",
       (unsigned long long) puts, (unsigned long long) n_port[PT_DDR], (unsigned long long) n_port[PT_L2],
       (unsigned long long) n_port[PT_MMR], deep_all, deep_ddr, (unsigned long long) irq_nz, (unsigned long long) irq_n,
       (unsigned long long) at_sid[72].nz, (unsigned long long) at_sid[72].n, (unsigned long long) at_restore_entry.nz,
       (unsigned long long) at_restore_entry.n, (unsigned long long) sy_nz, (unsigned long long) sy_n, (double) sy_wait / CCLK_HZ,
       (unsigned long long) (n_full[0] + n_full[1] + n_full[2]), (unsigned long long) dma_windows);
  char path[700];
  snprintf (path, sizeof path, "%s/wbuf.txt", emu_out_dir);
  FILE *f = fopen (path, "w");
  if (!f) return;
  fprintf (f, "op1emu --wbuf%s: the stores that left the core, %.6f s of unit time (src/wbuf.c says what is the book's and what a guess)\n\n",
           wb_cost ? "" : "-observe", (double) now / CCLK_HZ);
  fprintf (f, "PARAMETERS\n");
  for (int i = 0; wp[i].name; i++) {
    if (!strncmp (wp[i].name, "restore", 7)) fprintf (f, "  %-11s %08x   %s [%s]\n", wp[i].name, (u32) wp[i].v, wp[i].what, wp[i].src);
    else fprintf (f, "  %-11s %-10g %s [%s]\n", wp[i].name, wp[i].v, wp[i].what, wp[i].src);
  }
  fprintf (f, "  SYSCFG at the stop %08x: MPWEN (posted system-register writes) %s\n", SYSCFGREG, SYSCFGREG & 0x200 ? "set" : "clear");
  fprintf (f, "\nSTORES LEAVING THE CORE\n");
  for (int c = 0; c < NCLS; c++) fprintf (f, "  %-24s %12llu\n", cls_name[c], (unsigned long long) n_put[c]);
  for (int p = 0; p < NPT; p++) fprintf (f, "  to %-21s %12llu   (reads taking its port: %llu)   time in a buffer: mean %.1f max %llu cycles\n", pt_name[p],
                                         (unsigned long long) n_port[p], (unsigned long long) n_fill[p],
                                         age_n[p] ? (double) age_sum[p] / age_n[p] : 0.0, (unsigned long long) age_max[p]);
  fprintf (f, "  gathered into an entry already waiting (the same eight bytes): %llu\n", (unsigned long long) n_gather);
  fprintf (f, "  reads that went before waiting writes: %llu (%llu cycles of delay)\n", (unsigned long long) n_defer, (unsigned long long) defer_cycles);
  for (int q = 0; q < NQ; q++) fprintf (f, "  %-24s deepest %2d; found full %llu times (%llu cycles %s)\n", q_name[q], deep_q[q],
                                        (unsigned long long) n_full[q], (unsigned long long) full_cycles[q], wb_cost ? "waited" : "it would have waited");
  if (n_over) fprintf (f, "  entries beyond the table (not followed): %llu\n", (unsigned long long) n_over);
  fprintf (f, "\nOCCUPANCY (entries in all the buffers; share of the time; and as each new entry found it, itself counted)\n");
  fprintf (f, "  %3s %14s %9s   %14s %9s   %12s\n", "n", "cycles (all)", "%", "cycles (DDR)", "%", "arrivals");
  for (int i = 0; i < HN; i++)
    if (h_all[i] || h_ddr[i] || h_put[i])
      fprintf (f, "  %3d %14llu %9.5f   %14llu %9.5f   %12llu\n", i, (unsigned long long) h_all[i], total ? 100.0 * h_all[i] / total : 0.0,
               (unsigned long long) h_ddr[i], total ? 100.0 * h_ddr[i] / total : 0.0, (unsigned long long) h_put[i]);
  fprintf (f, "  deepest: %d in all, %d to DDR\n", deep_all, deep_ddr);
  fprintf (f, "\nAT EACH INTERRUPT'S ENTRY, by level (count; how often stores to DDR were still in a buffer)\n");
  for (int i = 0; i < 16; i++) if (at_ivg[i].n) { char n[48]; snprintf (n, sizeof n, "  IVG%d%s", i, i == 3 ? " (exception)" : i == 6 ? " (core timer)" : i == 11 ? " (system)" : ""); at_line (f, n, &at_ivg[i]); }
  fprintf (f, "\nAT EACH SYSTEM INTERRUPT'S ENTRY, by source\n");
  for (int i = 0; i < 256; i++) if (at_sid[i].n) { char n[48]; snprintf (n, sizeof n, "  source %d%s", i, i == 72 ? " (the eMMC host)" : ""); at_line (f, n, &at_sid[i]); }
  fprintf (f, "\nAT THE SCHEDULER'S RESTORE\n");
  { char n[64]; snprintf (n, sizeof n, "  its entry %08x", k_restore); at_line (f, n, &at_restore_entry);
    snprintf (n, sizeof n, "  the loop registers' loads %08x", k_rlo); at_line (f, n, &at_restore_loads); }
  fprintf (f, "\nAT EACH SSYNC / CSYNC, by PC (%s)\n", k_csync_sys ? "CSYNC waits as SSYNC: csync_sys = 1" : "CSYNC does not wait for the system side: the book");
  static struct bypc sorted[NPC];
  memcpy (sorted, syncs, sizeof sorted);
  qsort (sorted, NPC, sizeof sorted[0], by_n);
  for (int i = 0; i < NPC && sorted[i].a.n; i++) {
    char n[96]; snprintf (n, sizeof n, "  %s %08x %.24s", sorted[i].kind ? "SSYNC" : "CSYNC", sorted[i].pc, emu_sym (sorted[i].pc));
    at_line (f, n, &sorted[i].a);
    if (sorted[i].wait) fprintf (f, "%-44s waited %llu cycles in all, %llu at most\n", "", (unsigned long long) sorted[i].wait, (unsigned long long) sorted[i].wait_max);
  }
  fprintf (f, "\nAT EACH EVENT OF ANOTHER MODEL (wb_note_event)\n");
  for (int i = 0; i < NEV && evs[i].what[0]; i++) { char n[80]; snprintf (n, sizeof n, "  %.40s", evs[i].what); at_line (f, n, &evs[i].a); }
  fprintf (f, "  IDMAC windows: %llu, %.6f s open in all, the longest %llu cycles\n", (unsigned long long) dma_windows, (double) dma_cycles / CCLK_HZ, (unsigned long long) dma_longest);
  fprintf (f, "\nCONDITIONS (candidates for a hang's mechanism: counted always; --wbuf-stall NAME[:K][@SECONDS] stops the run at one. GUESSES: the books describe no hang)\n");
  for (int c = 0; c < NCOND; c++) {
    if (c == C_IRQSID && stall_sid < 0) continue;
    fprintf (f, "  %-9s K=%-5llu %12llu   first at %.6f s (PC %08x), last at %.6f s   %s\n", cond_def[c].name, (unsigned long long) cond_k[c],
             (unsigned long long) cond[c].n, (double) cond[c].first / CCLK_HZ, cond[c].first_pc, (double) cond[c].last / CCLK_HZ, cond_def[c].what);
  }
  fclose (f);
}

/* ------------------------------------------------------------------ --self-test wbuf: planted cases */
void devices_init (void);
void tm_cpu_init (void); void tm_cpu_page (u32 pg, u32 cacheable); void tm_data (u32 a, int size, int write);
void tm_cache_op_test (int op, u32 a); void tm_step_plain (u32 pc);
extern int tm_cpu, emu_fast;
static int st_fail, st_n;
static void expect (const char *what, int ok) { st_n++; if (!ok) st_fail++; printf ("  %s: %s\n", ok ? "ok  " : "FAIL", what); }
static void st_reset (int cost)
{
  wb_cost = cost; wb_stopped = 0;
  wb_init ();
  memset (h_all, 0, sizeof h_all); memset (h_ddr, 0, sizeof h_ddr); memset (h_put, 0, sizeof h_put);
  memset (n_put, 0, sizeof n_put); memset (n_full, 0, sizeof n_full); memset (cond, 0, sizeof cond);
  memset (at_ivg, 0, sizeof at_ivg); memset (at_sid, 0, sizeof at_sid); memset (syncs, 0, sizeof syncs);
  memset (&at_restore_entry, 0, sizeof at_restore_entry); memset (evs, 0, sizeof evs);
  n_gather = n_defer = 0; deep_all = deep_ddr = 0;
}
int wb_selftest (void)
{
  emu_log = fopen ("/dev/null", "w");
  mem_init ();
  { extern int sec_book; sec_book = 1; }
  devices_init ();
  emu_fast = 0;
  memset (&cpu->state, 0, sizeof cpu->state);
  cec.ipend = 1u << 15; cec.imask = 0xffff;
  SYSCFGREG = 0x130;
  { extern void wb_note_event (const char *); wb_on = 0; wb_note_event ("idmac start"); }
  expect ("with --wbuf off, wb_note_event does nothing", !evs[0].what[0] && !W.dma);
  wb_on = 1; tm_cpu = 1; tm_cpu_init ();
  const u32 U = 0x80400000, C = 0x80300000, T = 0x80500000;   /* an uncached, a write-back and a write-through DDR page */
  tm_cpu_page (C >> 12, 0x1000); tm_cpu_page ((C >> 12) + 4, 0x1000); tm_cpu_page ((C >> 12) + 8, 0x1000);
  tm_cpu_page (T >> 12, 0x5000); tm_cpu_page (U >> 12, 0);
  printf ("--wbuf (with --timing cpu)\n");
  /* uncached stores */
  st_reset (1); emu_time = 1000000;
  tm_data (U, 4, 1);
  expect ("an uncached store to DDR stands in the Read/Write buffer at once", W.n == 1 && W.nddr == 1 && W.nq[Q_RW] == 1);
  tm_data (U + 4, 4, 1);
  expect ("a second store into the same eight bytes gathers into the entry (PRM 7-37)", W.n == 1 && n_gather == 1);
  tm_data (U + 8, 4, 1);
  expect ("a store into the next eight bytes is a new entry", W.n == 2);
  emu_time += 1000; advance (emu_time, 1);
  expect ("after its time on the port the buffer is empty", W.n == 0 && age_n[PT_DDR] >= 2);
  /* write-back: nothing leaves until a line is put out */
  st_reset (1); emu_time += 1000;
  tm_data (C + 0x40, 4, 1); emu_time += 1000; advance (emu_time, 1);
  expect ("a store to a write-back page leaves nothing in a buffer (PRM 7-10)", W.n == 0 && n_put[WB_VICTIM] == 0);
  tm_data (C + 0x4040, 4, 1); tm_data (C + 0x8040, 4, 0);  /* the same set, two ways: the third puts the first out */
  expect ("a dirty line replaced by a fill goes out through the Fill/Victim buffer, by its own address",
          n_put[WB_VICTIM] == 1 && W.nq[Q_FV] == 1 && (W.e[0].addr & ~31u) == C + 0x40 && W.nddr_victim == 1);
  emu_time += 1000; advance (emu_time, 1);
  tm_cache_op_test (2, C + 0x4040);
  expect ("FLUSH of a dirty line puts it into the Fill/Victim buffer", n_put[WB_FLUSH] == 1 && W.nq[Q_FV] == 1);
  emu_time += 1000; advance (emu_time, 1);
  tm_cache_op_test (2, C + 0x4040);
  expect ("FLUSH of a clean line puts nothing out", n_put[WB_FLUSH] == 1 && W.n == 0);
  /* write-through */
  tm_data (T, 4, 1);
  expect ("a store to a write-through page goes out at once (PRM 7-10)", n_put[WB_WT] == 1 && W.nq[Q_RW] == 1);
  /* a system register: one at a time with MPWEN clear */
  st_reset (1); emu_time += 1000;
  { u64 t0 = emu_time; tm_data (0x20004000, 4, 1); tm_data (0x20004008, 4, 1);
    expect ("with MPWEN clear a second system-register write waits for the first (SYSCFG bit 9)", n_full[Q_MMR] == 1 && emu_time > t0 && W.nq[Q_MMR] == 1); }
  SYSCFGREG |= 0x200; st_reset (1); emu_time += 1000;
  { u64 t0 = emu_time; tm_data (0x20004000, 4, 1); tm_data (0x20004008, 4, 1);
    expect ("with MPWEN set the writes are posted: no wait, two outstanding", n_full[Q_MMR] == 0 && emu_time == t0 && W.nq[Q_MMR] == 2); }
  SYSCFGREG &= ~0x200u;
  /* the syncs, through the instruction's own path */
  st_reset (1); emu_time += 1000;
  const u32 L = 0x11a00100;
  mem_write16 (L, 0x0023); mem_write16 (L + 2, 0x0024); mem_write16 (L + 4, 0x0000);
  tm_cache_op_test (2, C + 0x40); tm_data (C + 0x40, 4, 1); tm_cache_op_test (2, C + 0x40);
  tm_data (U + 0x100, 4, 1);
  { int before = W.n; u64 t0 = emu_time;
    tm_step_plain (L);
    struct bypc *b = bypc_get (syncs, L, 0);
    expect ("CSYNC is counted at its PC with what was pending", b && b->a.n == 1 && b->a.nz == 1 && before >= 1);
    expect ("CSYNC does not wait for the system-side buffers here (PRM 7-29: csync_sys = 0)", b && b->wait == 0);
    (void) t0; }
  tm_cache_op_test (2, C + 0x40); tm_data (C + 0x40, 4, 1); tm_cache_op_test (2, C + 0x40);
  { u64 t0 = emu_time; int before = W.n;
    tm_step_plain (L + 2);
    struct bypc *b = bypc_get (syncs, L + 2, 1);
    expect ("SSYNC empties the buffers and costs the wait (PRM 7-29, 8-158)", before >= 1 && W.n == 0 && emu_time >= t0 + 40 && b && b->a.n == 1 && b->a.nz == 1); }
  /* a full buffer */
  st_reset (1); emu_time += 100000;
  { u64 t0 = emu_time;
    for (u32 i = 0; i < k_fv; i++) wb_put (WB_VICTIM, C + 0x1000 + 32 * i, emu_time, 40);
    expect ("the Fill/Victim buffer takes fv_depth lines without a wait", n_full[Q_FV] == 0 && (u32) W.nq[Q_FV] == k_fv);
    u64 w = wb_put (WB_VICTIM, C + 0x2000, emu_time, 40);
    expect ("one more waits for the first to leave (PRM 7-42: the pipeline stalls)", n_full[Q_FV] == 1 && w == 40 && (u32) W.nq[Q_FV] == k_fv);
    st_reset (0); emu_time = t0 + 100000;
    for (u32 i = 0; i < k_fv; i++) wb_put (WB_VICTIM, C + 0x1000 + 32 * i, emu_time, 40);
    w = wb_put (WB_VICTIM, C + 0x2000, emu_time, 40);
    expect ("counting only (--wbuf-observe): the wait is counted, the clock is not touched", n_full[Q_FV] == 1 && w == 0 && full_cycles[Q_FV] >= 40); }
  /* reads before writes */
  st_reset (1); emu_time += 100000;
  wb_put (WB_VICTIM, C + 0x1000, emu_time, 40); wb_put (WB_VICTIM, C + 0x1020, emu_time, 40);
  advance (emu_time, 1);
  wb_fill (C + 0x3000, emu_time, 54);
  { u64 d = drained_at (emu_time);
    expect ("a fill goes before a write that has not started; one under way is not cut (PRM 7-26)", n_defer == 1 && d == emu_time + 40 + 54 + 40); }
  /* the counts at an interrupt's entry, at the restore, at an event */
  st_reset (1); emu_time += 100000;
  wb_put (WB_VICTIM, C + 0x1000, emu_time, 40);
  cec.sid = 72; wb_irq_entry (11, 0x85000000);
  expect ("an interrupt's entry with a DDR store pending is counted by level and by system source", at_ivg[11].n == 1 && at_ivg[11].nz == 1 && at_sid[72].nz == 1 && at_sid[72].nz_victim == 1 && cond[C_IRQ].n == 1);
  emu_time += 1000; wb_irq_entry (11, 0x85000000);
  expect ("one with nothing pending is counted as such", at_sid[72].n == 2 && at_sid[72].nz == 1);
  wb_put (WB_UNC, U + 0x40, emu_time, 8);
  expect ("the restore's PCs are watched", wb_watch_pc (0x8c04f1ac) && wb_watch_pc (0x8c04f256) && wb_watch_pc (0x8c04f276) && !wb_watch_pc (0x8c04f278));
  wb_pc (0x8c04f1ac, emu_time);
  expect ("the restore's entry with a DDR store pending is counted", at_restore_entry.n == 1 && at_restore_entry.nz == 1 && cond[C_RESTORE].n == 1);
  /* the IDMAC's window */
  st_reset (1); emu_time += 100000;
  wb_put (WB_VICTIM, C + 0x1000, emu_time, 40);
  wb_note_event ("idmac start (read)");
  expect ("an IDMAC start with a DDR store pending is counted", cond[C_DMASTART].n == 1 && W.dma && evs[0].a.nz == 1);
  emu_time += 1000; advance (emu_time, 1);
  wb_put (WB_VICTIM, C + 0x1020, emu_time, 40);
  { u64 d = drained_at (emu_time);
    expect ("with the window open a DDR write takes dma_slow times as long (a GUESS), and its arrival is counted", d == emu_time + (u64) (40 * k_dma_slow) && cond[C_DMAPUT].n == 1); }
  tm_cpu_page (0x08010000 >> 12, 0x1000);
  tm_data (0x08010000, 4, 0);
  expect ("a core access to L2 while a dirty line's write to DDR is pending is counted (the classic 05000220 pattern)", cond[C_X220].n == 1 && cond[C_X220DMA].n == 1);
  emu_time += 5000; wb_note_event ("idmac end");
  expect ("the window closes and its length is kept", !W.dma && dma_longest >= 6000 && dma_longest < 6200);
  /* the experiment's stop */
  st_reset (1); emu_time += 100000;
  { char *av[] = { "op1emu", "--wbuf-stall", "dmaput:1" }; int i = 1; wb_option (3, av, &i); }
  wb_note_event ("idmac start");
  wb_put (WB_VICTIM, C + 0x1000, emu_time, 40);
  expect ("--wbuf-stall dmaput:1 stops the run when a DDR store enters with the IDMAC's window open (an experiment, a GUESS)", wb_stopped == 1);
  wb_note_event ("idmac end");
  /* the histogram */
  st_reset (1); emu_time += 100000;
  { u64 t0 = emu_time; occ_t = t0;
    wb_put (WB_VICTIM, C + 0x1000, emu_time, 40); emu_time += 100; advance (emu_time, 1);
    expect ("the occupancy's histogram is by time: 40 cycles with one entry, 60 with none", h_all[1] == 40 && h_all[0] == 60 && h_ddr[1] == 40 && h_put[1] == 1 && deep_all == 1); }
  printf ("%d checks, %d failed\n", st_n, st_fail);
  return st_fail ? 1 : 0;
}
