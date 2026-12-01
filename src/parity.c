/* open-field emulator: parity modes (emulator-parity, 2026-11-28). All off unless asked for; off, nothing here runs
 * and every output is the build's before it.
 *
 *  --hazards            a checker beside the plain loop (the block engine and the JIT are switched off): every executed
 *                       sequence Analog Devices' documents say the silicon treats otherwise than a simple model, by PC:
 *                         19000010  STI with fewer than two instructions before the next CLI (interrupts stay off on
 *                                   silicon; here they are served between the two)
 *                         19000045  TESTSET
 *                         19000047  code changed where it had run with the branch predictor on (a write into executed
 *                                   code; and a predictor entry learned from other bytes than now stand at its address)
 *                         19000054  an IVG11 taken inside IVG11 (self-nested) right after a jump, call or return
 *                         19000058  a system register read that is not padded and aligned as ADI's workaround asks
 *                       and the ABI where pack code meets the firmware: L0-L3 not 0 at a call or a return across the
 *                       line, a register the callee must keep that came back changed, a circular step with the index
 *                       outside its buffer.
 *                       Writes OUT/hazards.txt at the stop.
 *  --anomaly-sti        with --hazards: behave as the silicon does for 19000010 (no interrupt between STI and a CLI
 *                       that follows within two instructions).
 *  --sec-nest           the SEC hands a source of higher priority to the core while another is being served (IVG11
 *                       inside IVG11, as on the unit; without it one source at a time).
 *  --irq-jitter SEED[,PPM[,J]]  SPORT0's block and the display's TE pulse drift (parts per million; seeded when not
 *                       given) and jitter (J cycles) against the core's clock, so that every phase against the tick
 *                       comes by. Without it the block falls on 441 fixed phases of the 1 ms tick.
 *  --ram-garbage SEED   RAM holds seeded noise at the start in place of zeros (what the image loads goes over it).
 *  --freeze-stop S      stop, with the registers and the tasks, when the firmware has logged nothing for S seconds of
 *                       the unit's time while SPORT0 runs.
 *  --poke-audio PC,SEED[,MODE]  at each entry of PC (a process function (this, left, right, ..)) the 64 words of
 *                       left and right are overwritten with test signal (extremes, full-scale noise, bursts).
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "emu.h"
#include "emu_bus.h"
typedef int64_t s64;
typedef int32_t s32;

int pa_hazards, pa_anomaly_sti, pa_sec_nest, pa_jitter, pa_cache, pa_l1par;
int pa_sti_block;                   /* 19000010 emulated: no interrupt check after this instruction */
u64 pa_last_log;                    /* the firmware's last log line (src/hle.c) */
static u64 pa_freeze_cycles;
static u64 rng_s;
static double jit_ppm_sport, jit_ppm_te;
static u32 jit_j = 64;
static u32 memout_lo, memout_n; static int pa_fatal_stop;
static u32 poke_pc, poke_mode; static u64 poke_rng; static u64 poke_n;

static void pa_l1_report (void);
static u64 rnd (u64 *s)
{
  u64 z = (*s += 0x9e3779b97f4a7c15ull);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}

/* ------------------------------------------------------------------ the findings: one row a (kind, pc, key) */
struct find { const char *kind; u32 pc, key; u64 n, first, last; char note[160]; };
#define NFIND 16384
static struct find finds[NFIND];
static int nfinds, finds_full;
static struct find *find_add (const char *kind, u32 pc, u32 key)
{
  u32 h = ((u32) (uintptr_t) kind * 2654435761u) ^ (pc * 40503u) ^ (key * 2246822519u);
  for (u32 i = 0; i < NFIND; i++) {
    struct find *f = &finds[(h + i) % NFIND];
    if (!f->kind) {
      if (nfinds > NFIND * 3 / 4) { finds_full = 1; return 0; }
      f->kind = kind; f->pc = pc; f->key = key; f->first = emu_time; nfinds++;
      f->n = 1; f->last = emu_time;
      return f;
    }
    if (f->kind == kind && f->pc == pc && f->key == key) { f->n++; f->last = emu_time; return 0; }
  }
  return 0;
}
static const char *task_name (void)
{
  static char nm[20];
  u32 tcb = mem_read32 (0x11802f24);
  if (!tcb || !mem_ptr (tcb + 52)) return "-";
  mem_read_str (tcb + 52, nm, sizeof nm);
  return nm;
}
static int cur_ivg (void) { for (int i = 0; i < 16; i++) if (cec.ipend & (1u << i) & ~0x10u) return i; return 16; }
#define FIND(kind, pc, key, ...) do { struct find *f_ = find_add (kind, pc, key); if (f_) { \
  snprintf (f_->note, sizeof f_->note, __VA_ARGS__); \
  LOG ("hazard: %s at %08x %s (%.3f s, task %s, level %d): %s\n", kind, (u32) (pc), emu_sym (pc), (double) emu_time / CCLK_HZ, \
       task_name (), cur_ivg (), f_->note); } } while (0)

/* ------------------------------------------------------------------ what code is whose */
static struct { u32 lo, hi; } img[512];
static int nimg;
void pa_image_range (u32 lo, u32 n) { if (nimg < 512 && n) { img[nimg].lo = lo; img[nimg].hi = lo + n; nimg++; } }
enum { C_FW = 0, C_ROM, C_PACK };
static u8 **img_bits;               /* by page: 2048 bits, one a halfword the image loads */
static void img_build (void)
{
  img_bits = calloc (1 << 20, sizeof (u8 *));
  for (int i = 0; i < nimg; i++)
    for (u32 a = img[i].lo & ~1u; a < img[i].hi; a += 2) {
      u8 **p = &img_bits[a >> 12];
      if (!*p) *p = calloc (256, 1);
      u32 h = (a & 0xfff) >> 1;
      (*p)[h >> 3] |= 1 << (h & 7);
    }
}
static inline int cls (u32 pc)
{
  if ((pc >> 20) == 0x040) return pc >= 0x0400ff00 && pc < 0x04010000 ? C_FW : C_ROM;
  if (__builtin_expect (!img_bits, 0)) img_build ();
  u8 *p = img_bits[pc >> 12];
  u32 h = (pc & 0xfff) >> 1;
  return p && (p[h >> 3] >> (h & 7) & 1) ? C_FW : C_PACK;
}
static inline u32 ilen (u16 w) { return (w & 0xf800) == 0xd800 || (w & 0xf800) == 0xc800 ? 8 : (w & 0xc000) == 0xc000 ? 4 : 2; }
static inline u16 fw16 (u32 a) { u8 *p = mem_ptr (a); return p ? (u16) (p[0] | p[1] << 8) : 0xffff; }

/* ------------------------------------------------------------------ executed code, and the predictor's entries */
static u8 **exec_bits;              /* by page: 2048 bits, one a halfword */
static inline void exec_mark (u32 pc)
{
  u8 **p = &exec_bits[pc >> 12];
  if (!*p) *p = calloc (256, 1);
  u32 h = (pc & 0xfff) >> 1;
  (*p)[h >> 3] |= 1 << (h & 7);
}
static inline int exec_seen (u32 a)
{
  u8 *p = exec_bits ? exec_bits[a >> 12] : 0;
  u32 h = (a & 0xfff) >> 1;
  return p && (p[h >> 3] >> (h & 7) & 1);
}
struct bpe { u32 src, w; u64 when; u8 valid; };
static struct bpe bp[128][2];
static u8 bp_lru[128];
static int bp_on (void) { return (SYSCFGREG >> 8) & 1; }
static void bp_learn (u32 pc, u32 w)
{
  struct bpe *s = bp[(pc >> 3) & 127];
  for (int i = 0; i < 2; i++) if (s[i].valid && s[i].src == pc) { s[i].w = w; bp_lru[(pc >> 3) & 127] = !i; return; }
  int v = !s[0].valid ? 0 : !s[1].valid ? 1 : bp_lru[(pc >> 3) & 127];
  s[v] = (struct bpe) { pc, w, emu_time, 1 };
  bp_lru[(pc >> 3) & 127] = !v;
}
void pa_bp_clear (void) { memset (bp, 0, sizeof bp); if (exec_bits) for (u32 i = 0; i < (1u << 20); i++) if (exec_bits[i]) memset (exec_bits[i], 0, 256); }

/* a write into a page that holds decoded instructions (core/emu_bus.h, src/emu.c) */
void pa_code_write2 (u32 a, u32 pc, const char *who)
{
  if (!pa_hazards || !exec_bits) return;
  a &= ~1u;
  if (!exec_seen (a)) return;
  int learned = 0;
  struct bpe *s = bp[(a >> 3) & 127];
  for (int i = 0; i < 2; i++) if (s[i].valid && (s[i].src & ~7u) == (a & ~7u)) learned = 1;
  static u32 wr_pc; static int wr_rows;
  if (pc != wr_pc) { wr_pc = pc; wr_rows = 0; }
  u32 key = learned || wr_rows++ < 24 ? a & ~7u : a & ~0xfffu;   /* a long copy over code: a row a page after 24 lines */
  FIND ("19000047 code changed after it ran, predictor on", pc, key,
        "write into %08x %s by %s; the predictor %s an entry of that fetch line; BPEN %d", a, emu_sym (a), who ? who : "the core",
        learned ? "HOLDS" : "holds no", bp_on ());
}
void pa_code_write (u32 a) { pa_code_write2 (a, PCREG, 0); }
void pa_code_write_range (u32 a, u32 n, const char *who)
{
  if (!pa_hazards || !exec_bits) return;
  for (u32 x = a & ~1u; x < a + n; x += 2) if (exec_bits[x >> 12]) pa_code_write2 (x, RETSREG, who); else x |= 0xffe;
}

/* ------------------------------------------------------------------ the ABI where pack code meets the firmware */
struct callrec { u32 ret, sp, callee, r[4], p[3], fp; u8 live; };
static struct callrec calls[64];
static int ncalls;
static u32 prev_pc, prev_len; static int prev_cls = -1, irq_between;
static u64 sti_at = ~0ull; static u32 sti_pc; static int sti_pending;
static u64 st_sysrd, st_selfnest, st_irq[16];

/* the interrupt stack (the supervisor's SP, in L1 data A under 0x11804000): its lowest point, sampled at every
   interrupt entry (and at every instruction at an interrupt level under --hazards) */
static u32 ks_min = 0xffffffff, ks_pc, ks_ipend, ks_top; static u64 ks_when; static int ks_depth_max;
static inline void ks_sample (u32 pc)
{
  u32 sp = SPREG;
  if (sp - 0x11800000u >= 0x8000u) return;
  if (sp > ks_top) ks_top = sp;
  if (sp < ks_min) { ks_min = sp; ks_pc = pc; ks_ipend = cec.ipend; ks_when = emu_time; }
}
void pa_irq_entry (int ivg, u32 oldpc)
{
  ks_sample (cec.evt[ivg & 15]);
  { int d = __builtin_popcount (cec.ipend & 0x7fe0); if (d > ks_depth_max) ks_depth_max = d; }
  if (pa_sec_nest && ivg == 11) { void sec_poll (void); sec_poll (); }
  if (!pa_hazards) return;
  irq_between = 1;
  st_irq[ivg & 15]++;
  sti_at = ~0ull;
  if (ivg == 11 && (RETIREG & 1)) {
    st_selfnest++;
    u16 w = fw16 (prev_pc);
    int br = (w & 0xf000) == 0x2000 || (w & 0xf000) == 0x1000 || (w & 0xff00) == 0xe200 || (w & 0xff00) == 0xe300
             || (w & 0xff00) == 0xde00 || w == 0x0010 || (w & 0xfff8) == 0x0050
             || (w & 0xfff8) == 0x0060 || (w & 0xfff8) == 0x0070 || (w & 0xfff8) == 0x0080;
    struct find *f = find_add (br ? "19000054 IVG11 inside IVG11 right after a branch (silicon 1.0, predictor on)"
                                  : "IVG11 inside IVG11 (self-nested)", oldpc, cec.sid);
    if (f) {
      snprintf (f->note, sizeof f->note, "source %u interrupted the handler at %08x; the instruction before, %08x, %s a jump, call or return",
                cec.sid, oldpc, prev_pc, br ? "IS" : "is not");
      LOG ("hazard: %s at %08x %s (%.3f s): %s\n", f->kind, oldpc, emu_sym (oldpc), (double) emu_time / CCLK_HZ, f->note);
    }
  }
}

/* a system register read (src/emu.c, mmr_read): ADI's padding for 19000058 */
void pa_sys_read (u32 addr, int size)
{
  if (!pa_hazards || addr < 0x20000000 || addr >= 0x30000000) return;
  st_sysrd++;
  u32 pc = PCREG;
  u16 w = fw16 (pc);
  u32 len = ilen (w);
  int ok = 0; const char *form;
  if ((w & 0xf800) == 0xd800) {
    form = "8-byte absolute load";
    ok = (pc & 7) == 2 && fw16 (pc - 2) == 0 && fw16 (pc + 8) == 0 && fw16 (pc + 10) == 0 && fw16 (pc + 12) == 0;
  } else if (len == 2) {
    form = "16-bit indirect load";
    ok = (pc & 7) == 0 && fw16 (pc + 2) == 0 && fw16 (pc + 4) == 0 && fw16 (pc + 6) == 0;
  } else if (len == 4) {
    form = "32-bit indirect load";
    ok = (pc & 7) == 6 && fw16 (pc - 6) == 0 && fw16 (pc - 4) == 0xc003 && fw16 (pc - 2) == 0x1800
         && fw16 (pc + 4) == 0 && fw16 (pc + 6) == 0 && fw16 (pc + 8) == 0;
  } else {                              /* not in ADI's text; TE's toolchain pads it as the 8-byte load */
    form = "a load in a multi-issue instruction";
    ok = (pc & 7) == 2 && fw16 (pc - 2) == 0 && fw16 (pc + 8) == 0 && fw16 (pc + 10) == 0 && fw16 (pc + 12) == 0;
  }
  /* never across a loop's bottom */
  for (int i = 0; ok && i < 2; i++) if (LCREG (i) && (LBREG (i) & ~1u) >= pc - 8 && (LBREG (i) & ~1u) < pc + len + 6) ok = 0;
  int c = cls (pc);
  if (ok) { find_add ("19000058 system register read, padded as ADI asks", pc, 0); return; }
  FIND ("19000058 system register read NOT padded", pc, 0, "%s of %08x at %08x (address mod 8 = %u) in %s code",
        form, addr, pc, pc & 7, c == C_FW ? "the firmware's" : c == C_ROM ? "the boot ROM's" : "a pack's");
}

/* a step of an index register with its L not 0. ADI (Programming Reference p. 1-12): L under 2^31, the modifier's
   magnitude under L, the index inside [B, B + L) before the step; "If any of these conditions is not satisfied, then
   processor behavior is not specified" (p. 6-8 says the modifier may equal L: counted apart). And whose L it is: a
   length a pack wrote must never be live when the firmware's or the ROM's code steps an index register. */
static u32 l_shadow[4], l_packval[4]; static u8 l_by_pack[4];
void pa_circ (u32 i, u32 l, u32 b, s32 m)
{
  if (!pa_hazards || !l) return;
  u32 am = (u32) (m < 0 ? -m : m);
  int n = -1;
  for (int k = 0; k < 4; k++) if (IREG (k) == i && LREG (k) == l && BREG (k) == b) { n = k; break; }
  if (n >= 0 && l_by_pack[n] && cls (PCREG) != C_PACK)
    FIND ("firmware or ROM code steps an index register while a pack's L is live", PCREG, 0, "I%d %08x B %08x L %08x M %d (level %d)", n, i, b, l, (int) m, cur_ivg ());
  if (i - b >= l || (l >> 31))
    FIND ("circular step with the index outside its buffer (ADI: not specified)", PCREG, 0, "I %08x B %08x L %08x M %d", i, b, l, (int) m);
  else if (am > l)
    FIND ("circular step with the modifier over L (ADI: not specified)", PCREG, 0, "I %08x B %08x L %08x M %d", i, b, l, (int) m);
  else if (am == l)
    find_add ("circular step with the modifier equal to L (p. 1-12 asks for less, p. 6-8 allows it)", PCREG, 0);
  else find_add (cls (PCREG) == C_PACK ? "circular steps in spec, pack code (count)" : "circular steps in spec, firmware or ROM code (count)", PCREG & ~0xfffu, 0);
}

/* before each instruction of the plain loop */
void pa_step (u32 pc)
{
  if (!exec_bits) exec_bits = calloc (1 << 20, sizeof (u8 *));
  u16 w = fw16 (pc);
  u32 len = ilen (w);
  /* the last instruction: did it jump? then the predictor learns it */
  if (prev_cls >= 0 && pc != prev_pc + prev_len && !irq_between && bp_on ()) {
    u16 pw = fw16 (prev_pc);
    if (pw != 0x0011 && pw != 0x0012 && pw != 0x0013 && pw != 0x0014) bp_learn (prev_pc, pw | (u32) fw16 (prev_pc + 2) << 16);
  }
  /* a predictor entry for this address, learned from other bytes */
  {
    struct bpe *s = bp[(pc >> 3) & 127];
    for (int i = 0; i < 2; i++)
      if (s[i].valid && s[i].src == pc && s[i].w != (w | (u32) fw16 (pc + 2) << 16)) {
        FIND ("19000047 predictor entry learned from other code", pc, 0,
              "learned %.3f s ago from %08x, now %08x stands there (BPEN %d)", (double) (emu_time - s[i].when) / CCLK_HZ,
              s[i].w, w | (u32) fw16 (pc + 2) << 16, bp_on ());
        s[i].valid = 0;
      }
  }
  exec_mark (pc);
  for (u32 k = 2; k < len; k += 2) exec_mark (pc + k);
  if (__builtin_expect (cec.ipend & 0x7fec, 0)) ks_sample (pc);
  /* STI, CLI, TESTSET */
  if ((w & 0xfff8) == 0x0040) { sti_at = emu_insns; sti_pc = pc; sti_pending = 0; }
  else if ((w & 0xfff8) == 0x0030 && sti_at != ~0ull && emu_insns - sti_at <= 2) {
    FIND ("19000010 STI with fewer than two instructions before CLI", sti_pc, pc,
          "STI at %08x, CLI at %08x, %llu instruction(s) between: on silicon no interrupt gets in here", sti_pc, pc,
          (unsigned long long) (emu_insns - sti_at - 1));
    sti_at = ~0ull;
  }
  if ((w & 0xfff8) == 0x00b0) FIND ("19000045 TESTSET", pc, 0, "TESTSET executed");
  if (__builtin_expect ((w & 0xffc0) == 0x0240 || w == 0x0023 || w == 0x0024, 0)) {
    static const char *nm[] = { "cache instruction PREFETCH", "cache instruction FLUSHINV", "cache instruction FLUSH", "cache instruction IFLUSH" };
    if (w == 0x0023) find_add ("CSYNC", pc, 0); else if (w == 0x0024) find_add ("SSYNC", pc, 0);
    else find_add (nm[(w >> 3) & 3], pc, 0);
  }
  if (pa_anomaly_sti && (w & 0xfff8) == 0x0040) {
    u16 n1 = fw16 (pc + 2);
    if ((n1 & 0xfff8) == 0x0030) pa_sti_block = 1;                       /* STI; CLI */
    else if (ilen (n1) == 2 && (n1 & 0xf000) != 0x2000 && (n1 & 0xf000) != 0x1000 && (n1 & 0xff00) != 0x0000
             && (fw16 (pc + 4) & 0xfff8) == 0x0030) pa_sti_block = 2;    /* STI; one plain instruction; CLI */
  }
  /* whose L: the class of the code that last wrote each length register */
  for (int k = 0; k < 4; k++)
    if (__builtin_expect (LREG (k) != l_shadow[k], 0)) {
      l_shadow[k] = LREG (k);
      if (prev_cls == C_PACK) { l_by_pack[k] = LREG (k) != 0; l_packval[k] = LREG (k); }
      else l_by_pack[k] = LREG (k) != 0 && LREG (k) == l_packval[k];   /* the firmware putting a pack's length back (a context) */
    }
  /* the line between pack code and the firmware */
  int c = cls (pc);
  if (prev_cls >= 0 && c != prev_cls && !irq_between && (c == C_PACK || prev_cls == C_PACK)) {
    u16 pw = fw16 (prev_pc);
    int rti = pw == 0x0011 || pw == 0x0012 || pw == 0x0013;
    if (!rti) {
      if (LREG (0) | LREG (1) | LREG (2) | LREG (3))
        FIND ("L register not 0 across the line between pack code and the firmware", prev_pc, pc,
              "%08x -> %08x %s: L0 %x L1 %x L2 %x L3 %x", prev_pc, pc, emu_sym (pc), LREG (0), LREG (1), LREG (2), LREG (3));
      if (c == C_PACK && RETSREG == prev_pc + prev_len) {               /* the firmware calls pack code */
        struct callrec *r = &calls[ncalls++ & 63];
        *r = (struct callrec) { RETSREG, SPREG, pc, { DREG (4), DREG (5), DREG (6), DREG (7) }, { PREG (3), PREG (4), PREG (5) }, FPREG, 1 };
      } else if (prev_cls == C_PACK) {                                  /* pack code comes back */
        for (int k = 1; k <= 64; k++) {
          struct callrec *r = &calls[(ncalls - k) & 63];
          if (!r->live || r->ret != pc || r->sp != SPREG) continue;
          r->live = 0;
          char d[120] = ""; int nd = 0;
          for (int j = 0; j < 4; j++) if (r->r[j] != DREG (4 + j)) nd += snprintf (d + nd, sizeof d - nd, " R%d %08x->%08x", 4 + j, r->r[j], DREG (4 + j));
          for (int j = 0; j < 3; j++) if (r->p[j] != PREG (3 + j)) nd += snprintf (d + nd, sizeof d - nd, " P%d %08x->%08x", 3 + j, r->p[j], PREG (3 + j));
          if (r->fp != FPREG) nd += snprintf (d + nd, sizeof d - nd, " FP %08x->%08x", r->fp, FPREG);
          if (nd) FIND ("pack code came back with a kept register changed", r->callee, pc, "called from %08x, entry %08x:%s", pc, r->callee, d);
          break;
        }
      }
    }
  }
  prev_pc = pc; prev_len = len; prev_cls = c; irq_between = 0;
}

/* ------------------------------------------------------------------ --irq-jitter */
u64 pa_jit_sport (u64 t0, u64 n)
{
  double per = 64.0 * CCLK_HZ / 44100.0 * (1.0 + jit_ppm_sport * 1e-6);
  u64 when = t0 + (u64) (per * (double) n);
  if (jit_j) when += rnd (&rng_s) % (2 * jit_j + 1);
  return when;
}
u64 pa_jit_te (u64 period)
{
  s64 p = (s64) ((double) period * (1.0 + jit_ppm_te * 1e-6));
  p += (s64) (rnd (&rng_s) % (2 * 40 * (u64) jit_j + 1)) - 40 * (s64) jit_j;
  return (u64) p;
}

/* ------------------------------------------------------------------ --freeze-stop, --poke-audio */
extern int emu_sport;
void pa_block (u64 blocks)
{
  if (pa_freeze_cycles && emu_time > 30 * CCLK_HZ && emu_time - pa_last_log > pa_freeze_cycles) {
    pa_freeze_cycles = 0;
    emu_stop ("FREEZE: the firmware has logged nothing since %.3f s (now %.3f s) while SPORT0 runs; PC %08x %s, task %s, level %d",
              (double) pa_last_log / CCLK_HZ, (double) emu_time / CCLK_HZ, PCREG, emu_sym (PCREG), task_name (), cur_ivg ());
  }
}
/* the firmware's three silent stops (ADI's run-time library's fatal error: interrupts masked, four words written at
   0x8491bca0, IDLE for ever): reached, the emulator says so and stops */
static int fatal_hook (u32 pc, void *arg)
{
  u32 from = pc == 0x11a091b4 ? RETSREG : pc == 0x11a08a18 ? RETXREG : RETIREG;
  if (getenv ("WD_FATAL_GOES_ON")) {   /* the watchdog job's copy: say it and run what stands there now */
    LOG ("parity: THE FIRMWARE'S SILENT STOP is entered at %08x at %.3f s: general %u, specific 0x%x, value %08x, from %08x (task %s, level %d, SEQSTAT %08x); it goes on\n",
         pc, (double) emu_time / CCLK_HZ, DREG (0), DREG (1), DREG (2), from, task_name (), cur_ivg (), SEQSTATREG);
    return 0;
  }
  emu_stop ("THE FIRMWARE'S SILENT STOP at %08x: general code %u, specific code 0x%x, value %08x, from %08x %s (task %s, level %d, SEQSTAT %08x); "
            "on the unit: interrupts masked and IDLE for ever, these four words at 0x8491bca0", pc, DREG (0), DREG (1), DREG (2), from, emu_sym (from),
            task_name (), cur_ivg (), SEQSTATREG);
  return 0;
}
static u32 exc_pc, exc_n, exc_cause = 0x21;
/* --inject-exc PC,N[,CAUSE]: at the N-th arrival at PC an exception of CAUSE (default 0x21, an undefined instruction)
   is raised there, as if the instruction at PC had faulted: what the firmware then does is the thing to see */
static int exc_hook (u32 pc, void *arg)
{
  static u32 n;
  if (++n != exc_n) return 0;
  LOG ("parity: an exception 0x%x raised at %08x (task %s) at %.3f s (--inject-exc)\n", exc_cause, pc, task_name (), (double) emu_time / CCLK_HZ);
  mmr_store_set (0x20086030, mmr_store_get (0x20086030) | 1);   /* UART0's send DMA reads done: the handler's report over the serial port goes through, as on the unit */
  void cec_exception (SIM_CPU *, int);
  cec_exception (cpu, (int) exc_cause);
  return 1;
}
static u64 nmi_at; static u32 nmi_bits;
u64 pa_late_at, pa_late_us = 1000; int pa_late_n;
static void nmi_fire (void *arg)
{
  void cec_latch (SIM_CPU *, int);
  SEQSTATREG |= nmi_bits;
  LOG ("parity: an NMI raised at %.3f s with SEQSTAT bits %08x (--inject-nmi)\n", (double) emu_time / CCLK_HZ, nmi_bits);
  cec_latch (cpu, 2);
}
static int poke_hook (u32 pc, void *arg)
{
  u32 l = DREG (1), r = DREG (2);
  if (!mem_ptr (l) || !mem_ptr (r)) return 0;
  u32 m = poke_mode ? poke_mode : 1 + (u32) ((poke_n / 400) % 7);
  poke_n++;
  for (int i = 0; i < 64; i++) {
    u32 a, b; u64 x = rnd (&poke_rng);
    switch (m) {
    case 1: a = x; b = x >> 32; break;                                       /* full-scale noise, 32 bits */
    case 2: a = b = (x & 1) ? 0x7fffffff : 0x80000000; break;                /* the two extremes */
    case 3: a = 0x80000000; b = 0x80000000; break;                           /* the most negative word */
    case 4: a = 0x7fffffff; b = 0x7fffffff; break;
    case 5: a = (poke_n & 63) ? 0 : (u32) x; b = (poke_n & 63) ? 0 : (u32) (x >> 32); break;   /* silence, then a burst */
    case 6: a = (u32) ((s32) x >> (x >> 40 & 31)); b = (u32) ((s32) (x >> 32) >> (x >> 48 & 31)); break;  /* every scale */
    default: a = (i & 1) ? 0x7fffffff : 0x80000000; b = ~a; break;           /* Nyquist at full scale */
    }
    mem_write32 (l + 4 * i, a); mem_write32 (r + 4 * i, b);
  }
  return 0;
}

/* ------------------------------------------------------------------ options, the start, the report */
static int pa_option1 (int argc, char **argv, int *i);
static int pa_any;                   /* a parity option was given: only then do these modes write their line into emu.log */
int pa_option (int argc, char **argv, int *i) { int r = pa_option1 (argc, argv, i); if (r) pa_any = 1; return r; }
static int pa_option1 (int argc, char **argv, int *i)
{
  const char *o = argv[*i];
  if (!strcmp (o, "--hazards")) { pa_hazards = 1; return 1; }
  if (!strcmp (o, "--anomaly-sti")) { pa_anomaly_sti = 1; pa_hazards = 1; return 1; }
  if (!strcmp (o, "--sec-nest")) { pa_sec_nest = 1; return 1; }
  if (!strcmp (o, "--cache-model")) { pa_cache = 1; return 1; }
  if (!strcmp (o, "--irq-jitter") && *i + 1 < argc) {
    char *e; u64 seed = strtoull (argv[++*i], &e, 0);
    rng_s = seed * 0x2545f4914f6cdd1dull + 1;
    jit_ppm_sport = (double) (rnd (&rng_s) % 2001) / 10.0 - 100.0;      /* -100 .. +100 ppm */
    jit_ppm_te = (double) (rnd (&rng_s) % 20001) / 10.0 - 1000.0;       /* the panel's own oscillator: +-1000 ppm */
    if (*e == ',') { jit_ppm_sport = strtod (e + 1, &e); if (*e == ',') jit_j = strtoul (e + 1, 0, 0); }
    pa_jitter = 1;
    return 1;
  }
  if (!strcmp (o, "--ram-garbage") && *i + 1 < argc) { extern u64 pa_garbage_seed; pa_garbage_seed = strtoull (argv[++*i], 0, 0) | 1ull << 63; return 1; }
  if (!strcmp (o, "--l1-parity")) {
    pa_l1par = 1; pa_fatal_stop = 1;
    if (*i + 1 < argc && (!strcmp (argv[*i + 1], "flag") || !strcmp (argv[*i + 1], "nmi") || !strcmp (argv[*i + 1], "nmi8")))
      pa_l1par = !strcmp (argv[++*i], "flag") ? 1 : !strcmp (argv[*i], "nmi") ? 2 : 3;
    return 1;
  }
  if (!strcmp (o, "--late-irq") && *i + 1 < argc) {
    char *e; pa_late_at = strtoull (argv[++*i], &e, 0) * (CCLK_HZ / 1000); pa_late_n = 1;
    if (*e == ',') { pa_late_us = strtoull (e + 1, &e, 0); if (*e == ',') pa_late_n = atoi (e + 1); }
    return 1;
  }
  if (!strcmp (o, "--inject-exc") && *i + 1 < argc) {
    char *e; exc_pc = strtoul (argv[++*i], &e, 16); exc_n = 1;
    if (*e == ',') { exc_n = strtoul (e + 1, &e, 0); if (*e == ',') exc_cause = strtoul (e + 1, 0, 16); }
    pa_fatal_stop = 1; return 1;
  }
  if (!strcmp (o, "--fatal-stop")) { pa_fatal_stop = 1; return 1; }
  if (!strcmp (o, "--inject-nmi") && *i + 1 < argc) { char *e; nmi_at = strtoull (argv[++*i], &e, 0); nmi_bits = *e == ',' ? strtoul (e + 1, 0, 16) : 0; pa_fatal_stop = 1; return 1; }
  if (!strcmp (o, "--mem-out") && *i + 1 < argc) { char *e; memout_lo = strtoul (argv[++*i], &e, 16); if (*e == ',') memout_n = strtoul (e + 1, 0, 16); return 1; }
  if (!strcmp (o, "--freeze-stop") && *i + 1 < argc) { pa_freeze_cycles = (u64) (atof (argv[++*i]) * CCLK_HZ); return 1; }
  if (!strcmp (o, "--poke-audio") && *i + 1 < argc) {
    char *e; poke_pc = strtoul (argv[++*i], &e, 16);
    if (*e == ',') { poke_rng = strtoull (e + 1, &e, 0); if (*e == ',') poke_mode = strtoul (e + 1, 0, 0); }
    return 1;
  }
  return 0;
}
u64 pa_garbage_seed;
void pa_garbage (u8 *mem, u32 size, const char *name)
{
  if (!pa_garbage_seed) return;
  u64 s = pa_garbage_seed ^ ((u64) size << 20) ^ (u64) name[0] << 8 ^ (u64) name[3];
  u64 *q = (u64 *) mem;
  for (u32 i = 0; i < size / 8; i++) q[i] = rnd (&s);
}
void pa_init (void)
{
  { void pf_init (void); pf_init (); }
  if (pa_hazards || pa_l1par) { extern int emu_fast; emu_fast = 0; }
  if (pa_fatal_stop || pa_freeze_cycles) {
    hook_add (0x11a091b4, fatal_hook, 0, "parity: the firmware's silent stop (a call)");
    hook_add (0x11a08a18, fatal_hook, 0, "parity: the firmware's silent stop (an exception nobody handles)");
    hook_add (0x11a09d1c, fatal_hook, 0, "parity: the firmware's silent stop (an interrupt nobody handles)");
  }
  if (exc_pc) hook_add (exc_pc, exc_hook, 0, "parity: an exception on request");
  if (nmi_at) event_at (nmi_at * (CCLK_HZ / 1000), nmi_fire, 0);
  if (poke_pc) hook_add (poke_pc, poke_hook, 0, "parity: test signal into a process function");
  if (pa_any)
  LOG ("parity: hazards %d, anomaly-sti %d, sec-nest %d, irq-jitter %d (SPORT0 %+.1f ppm, the TE pulse %+.1f ppm, +-%u cycles), "
       "cache-model %d, ram-garbage %d, freeze-stop %.1f s, poke-audio %08x\n", pa_hazards, pa_anomaly_sti, pa_sec_nest, pa_jitter,
       jit_ppm_sport, jit_ppm_te, jit_j, pa_cache, pa_garbage_seed != 0, (double) pa_freeze_cycles / CCLK_HZ, poke_pc);
}
/* ------------------------------------------------------------------ --l1-parity [flag|nmi|nmi8]
 * TE's firmware switches L1 parity checking on for data and instructions (L1DM_DCTL = L1IM_ICTL = 0x207, bit 9 RDCHK).
 * ADI (Programming Reference p. 7-19..7-21): one parity bit a byte, written with every write by the core or by DMA; "On
 * power-up and upon reset, L1 SRAM and the parity bits are in an undefined state. Software must write to all locations of
 * L1 ... This is performed automatically by the processor Boot ROM code upon power-up"; a parity error on any L1 read, a
 * DMA's included, raises an NMI; the error registers name the 8 bytes of the read and a bit a bad byte.
 * The model: a byte of L1 is "written" once the image's records, the core, a ROM copy or a DMA has written it since the
 * image started. What te-boot and the boot ROM wrote before is NOT known here: if the ROM initialised all of L1, as ADI
 * says it does at power-up, no read below is an error on the unit. So: flag (the default) lists every read of a byte
 * never written, by PC, and every read of a written byte whose 8-byte word still holds a never-written one; nmi raises
 * the NMI at the first read of a never-written byte, with the status the firmware's handler reads (SEQSTAT bit 8 data or
 * 9 instruction by the core, 6 / 7 by a DMA; the address in L1DM_DPERR_STAT / L1IM_IPERR_STAT); nmi8 also at a read of a
 * word written in part. */
static u8 *l1w[4];                  /* a bit a byte: written */
static const u32 l1base[4] = { 0x11800000, 0x11900000, 0x11a00000, 0x11b00000 }, l1size[4] = { 0x8000, 0x8000, 0x10000, 0x4000 };
static const char *l1name[4] = { "L1 data A", "L1 data B", "L1 code", "L1 scratch" };
static u64 l1_reads, l1_bad, l1_part, l1_nmis;
static inline int l1reg (u32 a) { u32 r = (a - 0x11800000u) >> 20; return r < 4 && a - l1base[r] < l1size[r] ? (int) r : -1; }
static inline int l1get (int r, u32 off) { return l1w[r][off >> 3] >> (off & 7) & 1; }
void pa_l1_mark (u32 a, u32 n)
{
  for (u32 k = 0; k < n; k++) {
    int r = l1reg (a + k);
    if (r < 0) continue;
    if (!l1w[r]) l1w[r] = calloc (l1size[r] / 8, 1);
    u32 off = a + k - l1base[r];
    l1w[r][off >> 3] |= 1 << (off & 7);
  }
}
static void l1_error (u32 a, int size, int who, int partial, const char *by)
{
  int r = l1reg (a);
  u32 pc = who ? 0 : PCREG;
  const char *kind = partial ? "L1 parity: read of a written byte whose 8-byte word holds a never-written byte"
                   : who == 2 ? "L1 parity: instruction fetch of bytes never written" : who ? "L1 parity: a DMA read of bytes never written"
                   : "L1 parity: read of bytes never written since the image started";
  if (partial) l1_part++; else l1_bad++;
  FIND (kind, pc, a & ~7u, "%s %08x (%s + 0x%x), %d byte(s)%s%s", who == 2 ? "fetch at" : "address", a, l1name[r], a - l1base[r], size, by ? ", " : "", by ? by : "");
  if (pa_l1par >= 2 && (!partial || pa_l1par == 3) && !(cec.ipend & 0xf)) {
    int ins = r == 2;
    SEQSTATREG |= who == 1 ? (ins ? 1u << 7 : 1u << 6) : (ins ? 1u << 9 : 1u << 8);
    mmr_store_set (ins ? 0x1fc01014 : 0x1fc00014, ((a - l1base[r]) & ~7u) | 0x10000 << (a & 7));
    l1_nmis++;
    { void sec_core_event (int); sec_core_event (8); }   /* fidelity-sec: the SEC's source 8 (an L1 parity error), pending when the firmware has its SEN on */
    LOG ("parity: L1 parity NMI raised at %.3f s: %s, pc %08x %s\n", (double) emu_time / CCLK_HZ, kind, pc, pc ? emu_sym (pc) : "");
    void cec_latch (SIM_CPU *, int);
    cec_latch (cpu, 2);
  }
}
static void l1_read (u32 a, int size, int who, const char *by)
{
  int r = l1reg (a);
  if (r < 0) return;
  l1_reads++;
  if (!l1w[r]) l1w[r] = calloc (l1size[r] / 8, 1);
  u32 off = a - l1base[r];
  for (int k = 0; k < size && off + k < l1size[r]; k++) if (!l1get (r, off + k)) { l1_error (a, size, who, 0, by); return; }
  u8 w = l1w[r][off >> 3];
  if (__builtin_expect (w != 0xff, 0)) l1_error (a, size, who, 1, by);
}
/* the core against SPORT0's DMAs on the same L1 word: the send DMA reads its 2048-byte block (and the receive DMA writes
   its 1024) one 32-bit word at a time over the 64 frames; where is it when the core writes (reads) a word of the block?
   Counted: a core access to the 8 bytes the DMA is on at that moment. (Silicon arbitrates this; the count says how often
   the question comes up, by run.) */
static u32 sp_tx, sp_rx; static u64 sp_t0, sp_len = 580499, sp_txw, sp_txhit, sp_rxr, sp_rxhit, sp_hist[16];
void pa_l1_access (u32 a, int size, int write)
{
  if (write && a - sp_tx < 2048) {
    u64 pos = (emu_time - sp_t0) * 2048 / sp_len;
    sp_txw++; if (pos < 2048) sp_hist[pos >> 7]++;
    if (((a - sp_tx) & ~7u) == (pos & ~7ull)) { sp_txhit++; find_add ("L1: the core wrote the 8 bytes SPORT0's send DMA was reading at that moment (count)", PCREG, 0); }
  } else if (!write && a - sp_rx < 1024) {
    u64 pos = (emu_time - sp_t0) * 1024 / sp_len;
    sp_rxr++;
    if (((a - sp_rx) & ~7u) == (pos & ~7ull)) { sp_rxhit++; find_add ("L1: the core read the 8 bytes SPORT0's receive DMA was writing at that moment (count)", PCREG, 0); }
  }
  if (write) pa_l1_mark (a, size); else l1_read (a, size, 0, 0);
}
void pa_l1_step (u32 pc)
{
  /* L1 stays on the bus's slow path, whichever table the core reads and writes through now */
  /* (speed) only the pages that still hold a never-written byte, looked at again every 2^20 instructions; with
     OP1EMU_L1_ALL=1 all of L1, which also counts the core against SPORT0's DMA */
  static u32 open_pg[40]; static int n_open = -1; static int all = -1;
  if (all < 0) all = getenv ("OP1EMU_L1_ALL") != 0;
  if (n_open < 0 || (emu_insns & 0xfffff) == 0) {
    n_open = 0;
    for (int r = 0; r < 4; r++) for (u32 a = l1base[r]; a < l1base[r] + l1size[r]; a += 4096) {
      int full = !all && l1w[r] != 0;
      if (full) for (u32 k = 0; k < 512; k++) if (l1w[r][(a - l1base[r]) / 8 + k] != 0xff) { full = 0; break; }
      if (!full) open_pg[n_open++] = a >> 12;
    }
  }
  if (n_open && (emu_page_r[open_pg[0]] || emu_page_w[open_pg[0]] || emu_page_r[open_pg[n_open - 1]] || emu_page_w[open_pg[n_open - 1]]))
    for (int k = 0; k < n_open; k++) emu_page_r[open_pg[k]] = emu_page_w[open_pg[k]] = 0;
  if (pc - 0x11a00000u < 0x10000u) {
    u32 len = ilen (fw16 (pc));
    int r = 2; u32 off = pc - l1base[2];
    if (!l1w[r]) l1w[r] = calloc (l1size[r] / 8, 1);
    for (u32 k = 0; k < len && off + k < l1size[r]; k++) if (!l1get (r, off + k)) { l1_error (pc, len, 2, 0, 0); break; }
  }
}
void pa_l1_sport (u32 txd, u32 rxd)
{
  if (sp_t0 && emu_time - sp_t0 < 700000) sp_len = emu_time - sp_t0;
  sp_t0 = emu_time;
  if (mem_ptr (txd)) sp_tx = mem_read32 (txd + 4);
  if (mem_ptr (rxd)) sp_rx = mem_read32 (rxd + 4);
  if (mem_ptr (rxd)) pa_l1_mark (mem_read32 (rxd + 4), 64 * 4 * 4 + 0);     /* the receive DMA wrote its block (4 slots of 32 bits a frame) */
  if (mem_ptr (txd)) {
    u32 b = mem_read32 (txd + 4);
    for (u32 k = 0; k < 2048; k += 8) {
      int r = l1reg (b + k);
      if (r < 0) break;
      if (!l1w[r] || l1w[r][(b + k - l1base[r]) >> 3] != 0xff) { l1_error (b + k, 8, 1, 0, "SPORT0's send DMA"); break; }
    }
  }
}
static void pa_l1_report (void)
{
  LOG ("parity: L1 parity model: %llu core reads of L1 checked, %llu of bytes never written, %llu of words written in part, %llu NMIs raised\n",
       (unsigned long long) l1_reads, (unsigned long long) l1_bad, (unsigned long long) l1_part, (unsigned long long) l1_nmis);
  LOG ("parity: the core against SPORT0's DMA: %llu core writes into the send block, %llu onto the 8 bytes the DMA was reading; %llu core reads of the receive block, %llu on the 8 bytes it was writing\n",
       (unsigned long long) sp_txw, (unsigned long long) sp_txhit, (unsigned long long) sp_rxr, (unsigned long long) sp_rxhit);
  LOG ("parity:   where the send DMA stood (sixteenths of the block) when the core wrote the block:");
  for (int k = 0; k < 16; k++) LOG (" %llu", (unsigned long long) sp_hist[k]);
  LOG ("\n");
  for (int r = 0; r < 4; r++) {
    u32 n = 0;
    if (l1w[r]) for (u32 k = 0; k < l1size[r]; k++) n += l1get (r, k);
    LOG ("parity:   %s: %u of %u bytes written since the image started\n", l1name[r], n, l1size[r]);
  }
}
static int find_cmp (const void *a, const void *b)
{
  const struct find *x = a, *y = b;
  int k = strcmp (x->kind ? x->kind : "~", y->kind ? y->kind : "~");
  if (k) return k;
  return x->n < y->n ? 1 : x->n > y->n ? -1 : x->pc < y->pc ? -1 : x->pc > y->pc;
}
void pa_report (void)
{
  static int done; if (done++) return;
  if (memout_n) {                    /* --mem-out LO,LEN (hex): that memory at the stop, as a record for tools/bfin_sweep.py */
    char mp[600]; snprintf (mp, sizeof mp, "%s/001_%08x.bin", emu_out_dir, memout_lo);
    FILE *mf = fopen (mp, "wb");
    if (mf) { for (u32 k = 0; k < memout_n; k++) fputc (mem_read8 (memout_lo + k), mf); fclose (mf); }
  }
  if (ks_min != 0xffffffff)
    LOG ("parity: the interrupt stack (L1 data A): highest SP seen %08x, lowest %08x (%u bytes deep; the image's data ends at 0x11803000, %d bytes below the lowest), "
         "at pc %08x %s with IPEND %04x at %.3f s; most interrupt levels at once %d\n", ks_top, ks_min, ks_top - ks_min, (int) (ks_min - 0x11803000),
         ks_pc, emu_sym (ks_pc), ks_ipend, (double) ks_when / CCLK_HZ, ks_depth_max);
  if (pa_l1par) pa_l1_report ();
  if (pa_hazards || pa_cache || pa_sec_nest || pa_jitter || memout_n || pa_l1par) {
    LOG ("parity: the event vectors at the stop:");
    for (int i = 0; i < 16; i++) LOG (" EVT%d %08x", i, cec.evt[i]);
    LOG ("; IMASK %04x, L1DM_DCTL %08x, L1IM_ICTL %08x\n", cec.imask, mmr_store_get (0x1fc00004), mmr_store_get (0x1fc01004));
  }
  if (!pa_hazards && !pa_cache && !pa_l1par) return;
  char path[600];
  snprintf (path, sizeof path, "%s/hazards.txt", emu_out_dir);
  FILE *f = fopen (path, "w");
  if (!f) return;
  qsort (finds, NFIND, sizeof finds[0], find_cmp);
  fprintf (f, "# hazards of %.3f s of the unit's time, %llu instructions; %llu system register reads; interrupts by level:",
           (double) emu_time / CCLK_HZ, (unsigned long long) emu_insns, (unsigned long long) st_sysrd);
  for (int i = 0; i < 16; i++) if (st_irq[i]) fprintf (f, " IVG%d %llu", i, (unsigned long long) st_irq[i]);
  fprintf (f, "; IVG11 inside IVG11 %llu%s\n# kind\tpc\tsymbol\tcount\tfirst s\tlast s\tnote\n", (unsigned long long) st_selfnest,
           finds_full ? "; THE TABLE FILLED UP: rows are missing" : "");
  for (int i = 0; i < NFIND && finds[i].kind; i++)
    fprintf (f, "%s\t%08x\t%s\t%llu\t%.3f\t%.3f\t%s\n", finds[i].kind, finds[i].pc, emu_sym (finds[i].pc), (unsigned long long) finds[i].n,
             (double) finds[i].first / CCLK_HZ, (double) finds[i].last / CCLK_HZ, finds[i].note);
  fclose (f);
}

/* ------------------------------------------------------------------ --cache-model: the findings (src/timing_cpu.c) */
void tm_dma (u32 a, u32 n, int write, const char *who);
void pa_cache_find (int what, u32 a, const char *who)
{
  static const char *kind[] = {
    "cache: a DMA wrote memory under a line the data cache holds",
    "cache: a DMA wrote memory under a DIRTY line (the write-back will undo the DMA's bytes)",
    "cache: STALE READ: the CPU read a cached line whose memory a DMA has written since",
    "cache: the CPU wrote into a cached line whose memory a DMA has written since",
    "cache: a DMA region that the caches do not cover (L1 or an uncached page): coherent",
    "cache: a DMA region in CACHEABLE memory",
    "cache: a DMA read memory under a DIRTY line (it reads the bytes of before the CPU's writes)" };
  u32 pc = what == 2 || what == 3 ? PCREG : 0;
  struct find *f = find_add (kind[what], pc, what >= 4 ? (a & ~0xfffffu) | (who ? (u32) (uintptr_t) who & 0xff : 0) : a & ~0xfffu);
  if (f) {
    snprintf (f->note, sizeof f->note, "%08x%s%s", a, who ? ", " : "", who ? who : "");
    LOG ("hazard: %s at pc %08x %s (%.3f s, task %s): %s\n", f->kind, pc, pc ? emu_sym (pc) : "", (double) emu_time / CCLK_HZ, task_name (), f->note);
  }
}
/* SPORT0's block: the send DMA read its buffer, the receive DMA wrote its own */
void pa_sport_dma (u32 txd, u32 rxd)
{
  if (mem_ptr (txd)) tm_dma (mem_read32 (txd + 4), 64 * 8 * 4, 0, "SPORT0's send DMA");
  if (mem_ptr (rxd)) tm_dma (mem_read32 (rxd + 4), 64 * 4 * 4, 1, "SPORT0's receive DMA");
}
/* a DMA channel started through the plain register store (ADI's layout: ADDRSTART +4, CFG +8, XCNT +0xc, XMOD +0x10,
   YCNT +0x14, YMOD +0x18; CFG bit 1 WNR = into memory, bits 10:8 the element's size, bit 26 2D) */
void pa_dma_cfg (u32 base, u32 cfg)
{
  static char who[8][64]; static u32 whob[8]; int wi = 0;
  for (; wi < 7 && whob[wi] && whob[wi] != base; wi++) ;
  whob[wi] = base; snprintf (who[wi], sizeof who[wi], "the DMA channel at %08x (CFG %08x)", base, cfg);
  u32 addr = mmr_store_get (base + 4), xcnt = mmr_store_get (base + 0xc), ycnt = mmr_store_get (base + 0x14);
  s32 xmod = (s32) mmr_store_get (base + 0x10), ymod = (s32) mmr_store_get (base + 0x18);
  u32 msize = 1u << ((cfg >> 8) & 7); int twod = (cfg >> 26) & 1, wr = (cfg >> 1) & 1;
  if (!mem_ptr (addr) || !xcnt || xcnt > 1u << 20) { find_add ("cache: a DMA channel started whose memory is not RAM here (a device's bus) or whose registers are not plain", 0, base); return; }
  if (!twod) ycnt = 1;
  if (ycnt > 4096) ycnt = 4096;
  for (u32 y = 0; y < ycnt; y++) {
    if (xmod > 0 && mem_ptr (addr)) tm_dma (addr, (xcnt - 1) * (u32) xmod + msize, wr, who[wi]);
    addr += (xcnt - 1) * (u32) xmod + (u32) ymod;
  }
}

/* ------------------------------------------------------------------ --self-test parity: each mode catches a planted case */
int emu_run_until (u32 pc);
void devices_init (void);
void tm_cpu_init (void); void tm_cpu_page (u32 pg, u32 cacheable); void tm_data (u32 a, int size, int write);
int tm_dc_state (u32 a); void tm_cache_op_test (int op, u32 a);
extern int tm_cpu, emu_fast, emu_jit;
static int st_fail, st_n;
static u64 kind_count (const char *sub)
{
  u64 n = 0;
  for (int i = 0; i < NFIND; i++) if (finds[i].kind && strstr (finds[i].kind, sub)) n += finds[i].n;
  return n;
}
static void expect (const char *what, int ok) { st_n++; if (!ok) st_fail++; printf ("  %s: %s\n", ok ? "ok  " : "FAIL", what); }
static void put (u32 a, const u16 *w, int n) { for (int i = 0; i < n; i++) mem_write16 (a + 2 * i, w[i]); }
static void fresh (u32 pc)
{
  memset (&cpu->state, 0, sizeof cpu->state);
  cec.ipend = 1u << 15; cec.imask = 0xffff; cec.ilat = 0;
  SYSCFGREG = 0x130;                      /* the predictor on, as the firmware has it */
  SPREG = 0x80100000; PCREG = pc; prev_cls = -1; sti_at = ~0ull; pa_sti_block = 0;
  memset (l_shadow, 0, sizeof l_shadow); memset (l_by_pack, 0, sizeof l_by_pack); memset (l_packval, 0, sizeof l_packval);
}
#define RUN(prog, at, end) do { put (at, prog, sizeof prog / 2); fresh (at); if (!emu_run_until (end)) { printf ("  (the run stopped at %08x)\n", PCREG); } } while (0)
int pa_selftest (void)
{
  emu_log = fopen ("/dev/null", "w");
  mem_init ();
  { extern int sec_book; sec_book = 1; }
  devices_init ();
  pa_hazards = 1; emu_fast = 0;
  pa_image_range (0x8c000000, 0x10000);   /* "the firmware" for the tests; everything else in RAM counts as pack code */
  const u32 A = 0x85000000, F = 0x8c000000;
  printf ("--hazards\n");
  /* 19000010 */
  { static const u16 p[] = { 0x0040, 0x0031, 0x0000, 0x0000 }; u64 b = kind_count ("19000010"); RUN (p, A, A + 6);
    expect ("STI directly before CLI is caught (19000010)", kind_count ("19000010") == b + 1); }
  { static const u16 p[] = { 0x0040, 0x0000, 0x0031, 0x0000 }; u64 b = kind_count ("19000010"); RUN (p, A + 0x40, A + 0x46);
    expect ("STI, one instruction, CLI is caught", kind_count ("19000010") == b + 1); }
  { static const u16 p[] = { 0x0040, 0x0000, 0x0000, 0x0031, 0x0000 }; u64 b = kind_count ("19000010"); RUN (p, A + 0x80, A + 0x88);
    expect ("STI, two instructions, CLI is not flagged", kind_count ("19000010") == b); }
  /* 19000058: R0 = [P0 + 0x30] with P0 a system block */
  { static const u16 p[] = { 0x0000, 0x0000, 0xa300, 0x0000, 0x0000, 0x0000, 0x0000 }; u64 b = kind_count ("NOT padded");
    put (A + 0x100, p, 7); fresh (A + 0x100); PREG (0) = 0x2007f000; emu_run_until (A + 0x10c);
    expect ("a system register read off the 8-byte grid is caught (19000058)", kind_count ("NOT padded") == b + 1); }
  { static const u16 p[] = { 0xa300, 0x0000, 0x0000, 0x0000, 0x0000 }; u64 b = kind_count ("NOT padded"), c = kind_count ("padded as ADI");
    put (A + 0x140, p, 5); fresh (A + 0x140); PREG (0) = 0x2007f000; emu_run_until (A + 0x148);
    expect ("the same read aligned and padded as ADI asks passes", kind_count ("NOT padded") == b && kind_count ("padded as ADI") == c + 1); }
  { static const u16 p[] = { 0xa300, 0x0000, 0x0000, 0x0000, 0x0000 }; u64 b = kind_count ("19000058");
    put (A + 0x180, p, 5); fresh (A + 0x180); PREG (0) = 0x1fc02100; emu_run_until (A + 0x188);
    expect ("a core register read is not counted (the anomaly leaves core registers out)", kind_count ("19000058") == b); }
  /* 19000047: code that ran, changed; and a predictor entry of other bytes */
  { static const u16 p[] = { 0x0000, 0x0000, 0x0000, 0x0000 }; u64 b = kind_count ("code changed after it ran");
    RUN (p, A + 0x200, A + 0x206); PCREG = 0x8c000100; bus_write16 (A + 0x202, 0x6008);
    expect ("a write into code that has run is caught (19000047)", kind_count ("code changed after it ran") == b + 1);
    b = kind_count ("code changed after it ran"); bus_write16 (A + 0x2f0, 0x6008);
    expect ("a write into code that never ran is not flagged", kind_count ("code changed after it ran") == b); }
  { static const u16 p[] = { 0x2002, 0x0000, 0x0000, 0x0000 }; u64 b = kind_count ("predictor entry learned");
    RUN (p, A + 0x240, A + 0x246); bus_write16 (A + 0x240, 0x0000); fresh (A + 0x240); emu_run_until (A + 0x246);
    expect ("a jump learned by the predictor, then overwritten and run again, is caught", kind_count ("predictor entry learned") == b + 1); }
  /* the ABI across the line */
  { static const u16 f[] = { 0x0050 }, p[] = { 0x0000, 0x0000 }; u64 b = kind_count ("L register not 0");
    put (A + 0x300, p, 2); put (F, f, 1); fresh (F); PREG (0) = A + 0x300; LREG (2) = 4096; emu_run_until (A + 0x302);
    expect ("L2 = 4096 carried from the firmware into pack code is caught", kind_count ("L register not 0") == b + 1); }
  { static const u16 f[] = { 0x0060, 0x0000, 0x0000 }, p[] = { 0x600f, 0x0010 }; u64 b = kind_count ("kept register changed");
    put (A + 0x340, p, 2); put (F + 0x40, f, 3); fresh (F + 0x40); PREG (0) = A + 0x340; DREG (7) = 77; emu_run_until (F + 0x44);
    expect ("pack code that comes back with R7 changed is caught", kind_count ("kept register changed") == b + 1); }
  { static const u16 f[] = { 0x0060, 0x0000, 0x0000 }, p[] = { 0x6008, 0x0010 }; u64 b = kind_count ("kept register changed");
    put (A + 0x380, p, 2); put (F + 0x80, f, 3); fresh (F + 0x80); PREG (0) = A + 0x380; DREG (7) = 77; emu_run_until (F + 0x84);
    expect ("pack code that changes only R0 passes", kind_count ("kept register changed") == b); }
  /* a circular buffer left */
  { static const u16 p[] = { 0x9c00, 0x0000, 0x0000 }; u64 b = kind_count ("outside its buffer");
    put (A + 0x400, p, 3); fresh (A + 0x400); IREG (0) = 0x85001000; BREG (0) = 0x85002000; LREG (0) = 0x100; emu_run_until (A + 0x404);
    expect ("a circular step with I0 outside [B0, B0 + L0) is caught", kind_count ("outside its buffer") == b + 1);
    b = kind_count ("outside its buffer"); fresh (A + 0x400); IREG (0) = 0x85002010; BREG (0) = 0x85002000; LREG (0) = 0x100; emu_run_until (A + 0x404);
    expect ("the same step inside the buffer passes", kind_count ("outside its buffer") == b); }
  /* a pack's L live when the firmware steps an index register: pack code sets L0 and jumps into the firmware */
  { static const u16 f[] = { 0x9c00, 0x0000, 0x0000 }; u64 b = kind_count ("while a pack's L is live");
    static const u16 setl[] = { 0xe13c, 0x0020, 0x0050 };            /* L0 = 0x20 (X); JUMP (P0) */
    put (A + 0x440, setl, 3); put (F + 0x100, f, 3); fresh (A + 0x440); PREG (0) = F + 0x100; IREG (0) = 0x85002010; BREG (0) = 0x85002000;
    emu_run_until (F + 0x104);
    expect ("the firmware stepping I0 with an L0 that pack code wrote is caught", kind_count ("while a pack's L is live") == b + 1); }
  /* --anomaly-sti: the silicon's behaviour */
  printf ("--anomaly-sti\n");
  for (int mode = 0; mode < 2; mode++) {
    static const u16 h[] = { 0x600d, 0x0011 }, p[] = { 0x0040, 0x0031, 0x0000, 0x0000, 0x0000 };
    pa_anomaly_sti = mode;
    put (A + 0x500, h, 2); put (A + 0x540, p, 5); fresh (A + 0x540);
    cec.evt[7] = A + 0x500; cec.imask = 0x1f; DREG (0) = 0xffff; cec.ilat = 1 << 7; cec_pending = 1;
    emu_run_until (A + 0x548);
    if (!mode) expect ("without it, an interrupt pending at STI is served before the CLI that follows (R5 set by its handler)", DREG (5) == 1);
    else expect ("with it, as on silicon, the interrupt is not served between STI and CLI (R5 untouched, still latched)", DREG (5) == 0 && (cec.ilat & (1 << 7)));
  }
  pa_anomaly_sti = 0;
  /* --sec-nest */
  printf ("--sec-nest\n");
  for (int mode = 0; mode < 2; mode++) {
    pa_sec_nest = mode;
    fresh (A); cec.ilat = 0;
    mmr_write (0x2000400c, 4, 22); mmr_write (0x2000400c, 4, 35);                   /* nothing in service */
    mmr_write (0x20004000, 4, 1); mmr_write (0x20004400, 4, 1);
    mmr_write (0x20004800 + 8 * 22, 4, 0x1405); mmr_write (0x20004800 + 8 * 35, 4, 0x105);
    sec_raise (22);
    int a = (cec.ilat >> 11 & 1) && cec.sid == 22;
    cec.ilat = 0;                                                                   /* the core took it */
    sec_raise (35);
    int early = (cec.ilat >> 11 & 1);
    mmr_write (0x1fc02118, 4, 22);                                                  /* its handler read CEC_SID and wrote it back */
    int b = (cec.ilat >> 11 & 1) && cec.sid == 35;
    if (!mode) expect ("without it, source 35 (priority 1) waits while source 22 (priority 0x14) is served", a && !b);
    else expect ("with it, source 35 goes to the core while source 22 is served, once 22's handler has written CEC_SID back", a && b && !early);
    cec.ilat = 0; mmr_write (0x2000400c, 4, 35); mmr_write (0x2000400c, 4, 22);
    mmr_write (0x1fc02118, 4, 0); mmr_write (0x2000400c, 4, 35); cec.ilat = 0;   /* fidelity-sec: 35's own acknowledge and end */
  }
  pa_sec_nest = 0;
  { void sec2_selftest (void (*) (const char *, int)); sec2_selftest (expect); }   /* fidelity-sec */
  /* --irq-jitter */
  printf ("--irq-jitter\n");
  {
    static u8 seen[400000]; int distinct = 0, win = -1;
    for (u64 n = 1; n <= 40000; n++) { u32 ph = (u32) ((n * (64ull * CCLK_HZ) / 44100) % 400000); if (!seen[ph]) { seen[ph] = 1; distinct++; } }
    for (int w = 1000; w < 399000 && win < 0; w += 64) { int any = 0; for (int k = 0; k < 64; k++) any |= seen[w + k]; if (!any) win = w; }
    expect ("without it, SPORT0's block falls on 441 phases of the 1 ms tick, for ever", distinct == 441);
    int hits0 = 0, hits1 = 0; memset (seen, 0, sizeof seen); distinct = 0;
    rng_s = 12345; jit_ppm_sport = 37.0; jit_j = 64;
    for (u64 n = 1; n <= 40000; n++) {
      u32 p0 = (u32) ((n * (64ull * CCLK_HZ) / 44100) % 400000), p1 = (u32) (pa_jit_sport (0, n) % 400000);
      hits0 += p0 >= (u32) win && p0 < (u32) win + 64; hits1 += p1 >= (u32) win && p1 < (u32) win + 64;
      if (!seen[p1]) { seen[p1] = 1; distinct++; }
    }
    printf ("  (a planted window of 64 cycles at phase %d: %d blocks of 40,000 fall in it without, %d with; %d distinct phases with)\n", win, hits0, hits1, distinct);
    expect ("with it (37 ppm, +-64 cycles), a 64-cycle window the fixed phases never touch is hit", hits0 == 0 && hits1 > 0 && distinct > 20000);
  }
  /* --cache-model */
  printf ("--cache-model (with --timing cpu)\n");
  {
    pa_cache = 1; tm_cpu = 1; tm_cpu_init ();
    tm_cpu_page (0x80300000 >> 12, 0x1000);                /* a cacheable, write-back DDR page */
    u32 X = 0x80300040; u64 b0 = kind_count ("STALE READ"), b1 = kind_count ("under a line the data cache holds");
    fresh (A);
    tm_data (X, 4, 0);                                     /* the CPU reads: the line is in the cache */
    tm_dma (X, 64, 1, "the self-test's DMA");              /* a DMA writes memory under it */
    expect ("a DMA write under a cached line is caught", kind_count ("under a line the data cache holds") == b1 + 1 && (tm_dc_state (X) & 4));
    tm_data (X, 4, 0);
    expect ("the CPU's next read of that line is flagged as a stale read", kind_count ("STALE READ") == b0 + 1);
    tm_cache_op_test (1, X); tm_data (X, 4, 0);            /* FLUSHINV, then the read fills the line again */
    expect ("after FLUSHINV the read is fresh (no new flag)", kind_count ("STALE READ") == b0 + 1 && !(tm_dc_state (X) & 4));
    u64 b2 = kind_count ("DMA read memory under a DIRTY line");
    tm_data (X + 0x100, 4, 1); tm_dma (X + 0x100, 32, 0, "the self-test's DMA");
    expect ("a DMA read of memory under a dirty line is caught", kind_count ("DMA read memory under a DIRTY line") == b2 + 1);
    u64 b3 = kind_count ("do not cover"); tm_dma (0x119005a0, 2048, 0, "the self-test's DMA");
    expect ("a DMA region in L1 (SPORT0's buffers) is reported as outside the caches", kind_count ("do not cover") == b3 + 1);
  }
  /* --l1-parity */
  printf ("--l1-parity\n");
  {
    pa_l1par = 1; tm_cpu = 0;
    u32 X = 0x11904000; u64 b = kind_count ("never written since"), c = kind_count ("holds a never-written");
    fresh (A); pa_l1_step (A);
    bus_write16 (X, 0x1234);                                       /* a half written */
    (void) bus_read16 (X);
    expect ("a read of the half that was written passes as bytes, and is flagged as a word written in part", kind_count ("never written since") == b && kind_count ("holds a never-written") == c + 1);
    (void) bus_read32 (X);
    expect ("a 32-bit read over the half never written is caught", kind_count ("never written since") == b + 1);
    bus_write32 (X + 8, 1); bus_write32 (X + 12, 2); u64 d = kind_count ("L1 parity");
    (void) bus_read32 (X + 8);
    expect ("a read of a word written whole passes", kind_count ("L1 parity") == d);
    u64 e = kind_count ("DMA read of bytes never written");
    mem_write32 (0x11b01000, 0); mem_write32 (0x11b01004, 0x11905000); pa_l1_sport (0x11b01000, 0);
    expect ("SPORT0's send DMA reading a buffer never written is caught", kind_count ("DMA read of bytes never written") == e + 1);
    pa_l1par = 2; cec.ilat = 0; cec.ipend = 1u << 15;
    (void) bus_read32 (0x11906000);
    expect ("with nmi, the read raises the NMI with SEQSTAT's data parity bit, as the firmware's handler reads it", (cec.ilat & 4) && (SEQSTATREG & 0x100));
    pa_l1par = 0; cec.ilat = 0;
  }
  /* --ram-garbage */
  printf ("--ram-garbage\n");
  { u8 buf[64] = { 0 }, buf2[64] = { 0 }; pa_garbage_seed = 7 | 1ull << 63; pa_garbage (buf, 64, "DDR "); pa_garbage (buf2, 64, "DDR ");
    int nz = 0; for (int i = 0; i < 64; i++) nz += buf[i] != 0;
    expect ("memory is filled with noise, the same for the same seed", nz > 48 && !memcmp (buf, buf2, 64)); }
  printf ("%d checks, %d failed\n", st_n, st_fail);
  return st_fail != 0;
}

void wdg_nmi (void) { void cec_latch (SIM_CPU *, int); SEQSTATREG |= 0x400; LOG ("wdog: %.3f s: the NMI is raised (SEQSTAT.SYSNMI), the core at %08x\n", (double) emu_time / CCLK_HZ, PCREG); cec_latch (cpu, 2); }
