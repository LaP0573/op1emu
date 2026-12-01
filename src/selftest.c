/* open-field emulator: self-tests of the core and of the boot ROM's library.
 *
 *   op1emu --self-test mult            the 32 x 32 multiplies (dsp32mult, op1 = 1) against a model written from the
 *                                      ADSP-BF70x Blackfin+ Programming Reference (rev 1.0), apart from the core's code
 *   op1emu --self-test slots [N]       a slot's half-register load beside another write of the same register, and
 *                                      the firmware's pipelined loop built on it, through every engine
 *   op1emu --rom-compare ROM [N]       each function of src/rom.c against the boot ROM's own code (the owner's capture
 *                                      of it, unit/capture/<date>/memory/rom.bin), N random inputs a function plus the
 *                                      edge cases; prints each function's mismatches
 *
 * Nothing of the ROM is in this file: the ROM's code is run from the user's own file, and only its results are
 * compared.
 */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "emu.h"

int emu_call (u32 fn, u32 ret, u64 max);
int rom_hle_call (u32 addr);
const char *rom_hle_name (u32 addr);
int rom_map_file (const char *path);

typedef __int128 i128;

/* ------------------------------------------------------------------ random numbers (xorshift, fixed seed) */

static u64 rng = 0x9e3779b97f4a7c15ull;
static u32 rnd32 (void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (u32) (rng >> 16); }

/* ------------------------------------------------------------------ the 32 x 32 multiplies */

/* The model. Modes (the reference's M32MMOD tables): bit 3 M (mixed: the first operand signed, the second
   unsigned); 0 default (signed fraction), 1 T, 2 IS, 3 IS,NS, 4 FU, 5 TFU, 6 IU, 7 IU,NS.
   - a signed fraction that is not mixed is shifted left by one ("MAC Operation"); 0x80000000 * 0x80000000 is then
     2^63, which only a register result saturates (to 2^63 - 1; the firmware's own DSP self-test, fract_test.cpp:628,
     wants 2^63 in A1:0);
   - a 32-bit result of a fraction is the high word, rounded at bit 31 (RND_MOD 0: to even, 1: up) or truncated
     (T, TFU), saturated to the format; of an integer, saturated to 32 bits, or the low word with NS;
   - A1:0 is 72 bits, saturated to the format (signed or mixed: -2^71 .. 2^71 - 1, unsigned: 0 .. 2^72 - 1);
   - a pair takes the 64 bits (from a multiply: the product; from A1:0: saturated to 64 bits, the low 64 with NS:
     inferred, the reference does not spell out the 64-bit case). */
static int m_signed (int mode) { return mode < 4; }
static int m_frac (int mode) { return mode == 0 || mode == 1 || mode == 4 || mode == 5; }
static i128 m_prod (int mmod, u32 x, u32 y, int reg_result)
{
  int m = mmod >> 3, mode = mmod & 7;
  i128 a = m_signed (mode) ? (i128) (int32_t) x : (i128) x;
  i128 b = m_signed (mode) && !m ? (i128) (int32_t) y : (i128) y;
  i128 p = a * b;
  if (m_frac (mode) && m_signed (mode) && !m) {
    p *= 2;
    if (reg_result && p == ((i128) 1 << 63)) p = ((i128) 1 << 63) - 1;
  }
  return p;
}
static i128 m_clamp (i128 v, i128 lo, i128 hi) { return v < lo ? lo : v > hi ? hi : v; }
static u32 m_to32 (int mmod, i128 v, int rnd_mod)
{
  int m = mmod >> 3, mode = mmod & 7, sgn = m_signed (mode) || m;
  if (m_frac (mode)) {
    i128 q = v >> 32, r = v - (q << 32);
    if (!(mode == 1 || mode == 5)) {
      if (r > 0x80000000ll || (r == 0x80000000ll && (rnd_mod || (q & 1)))) q++;
    }
    return (u32) (sgn ? m_clamp (q, -((i128) 1 << 31), ((i128) 1 << 31) - 1) : m_clamp (q, 0, 0xffffffffll));
  }
  if (mode == 3 || mode == 7) return (u32) v;
  return (u32) (sgn ? m_clamp (v, -((i128) 1 << 31), ((i128) 1 << 31) - 1) : m_clamp (v, 0, 0xffffffffll));
}
static u64 m_to64 (int mmod, i128 v)
{
  int m = mmod >> 3, mode = mmod & 7, sgn = m_signed (mode) || m;
  if (mode == 3 || mode == 7) return (u64) v;
  return (u64) (sgn ? m_clamp (v, -((i128) 1 << 63), ((i128) 1 << 63) - 1) : m_clamp (v, 0, ((i128) 1 << 64) - 1));
}

static int selftest_mult (void)
{
  static const u32 edge[] = { 0, 1, 2, 3, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, 0xfffffffe, 0x40000000,
                              0xc0000000, 0x00010000, 0x0000ffff, 0x92492493, 0x55555555, 0xaaaaaaaa, 0x12345678,
                              0x7ffffffe, 0x3fffffff, 0xbfffffff };
  enum { NE = sizeof edge / sizeof edge[0], NV = NE + 12 };
  u32 val[NV];
  for (int i = 0; i < NE; i++) val[i] = edge[i];
  for (int i = NE; i < NV; i++) val[i] = rnd32 ();
  /* A1:0 before (A1.X, A1.W, A0.W) */
  static const u32 accs[][3] = { { 0, 0, 0 }, { 0, 0x12345678, 0x9abcdef0 }, { 0xff, 0xedcba987, 0x65432110 },
                                 { 0x7f, 0xffffffff, 0xfffffff0 }, { 0x80, 0, 0x10 }, { 0xff, 0xffffffff, 0xfffffff0 },
                                 { 0x00, 0x80000000, 0 } };
  static const int modes[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
  u64 cases = 0, bad = 0;
  int shown = 0;
  u32 pc = 0x80000000;
  for (unsigned mi = 0; mi < sizeof modes / sizeof modes[0]; mi++)
  for (int MM = 0; MM < 2; MM++)
  for (int P = 0; P < 2; P++)
  for (int op0 = 0; op0 < 4; op0++)
  for (int w0 = 0; w0 < 2; w0++) {
    int mmod = modes[mi];
    if (MM && (op0 || !w0)) continue;                  /* Mult32: OP0 00, W0 1 */
    if (!MM && op0 == 3 && !w0) continue;              /* nothing to do */
    for (int dst = 0; dst < 8; dst += 3)
    for (int i = 0; i < NV; i++)
    for (int j = 0; j < NV; j++)
    for (unsigned k = 0; k < (MM ? 1 : sizeof accs / sizeof accs[0]); k++)
    for (int rm = 0; rm < 2; rm++) {
      int src0 = 1, src1 = 6;
      u32 x = val[i], y = val[j];
      memset (&cpu->state, 0, sizeof cpu->state);
      for (int r = 0; r < 8; r++) DREG (r) = 0x11110000u * (r + 1) + r;
      DREG (src0) = x; DREG (src1) = y;
      AXREG (1) = accs[k][0]; AWREG (1) = accs[k][1]; AWREG (0) = accs[k][2]; AXREG (0) = 0x5a;
      ASTATREG (rnd_mod) = rm;
      cec.ipend = IVG15_B;
      u16 w[2] = { (u16) (0xc200 | mmod << 5 | MM << 4 | P << 3 | 1), (u16) (w0 << 13 | op0 << 11 | dst << 6 | src0 << 3 | src1) };
      mem_write16 (pc, w[0]); mem_write16 (pc + 2, w[1]); mem_write16 (pc + 4, 0); mem_write16 (pc + 6, 0);
      PCREG = pc;
      interp_insn_bfin (cpu, pc);
      /* the model */
      u32 er[8]; for (int r = 0; r < 8; r++) er[r] = 0x11110000u * (r + 1) + r;
      er[src0] = x; er[src1] = y;
      int sgn = m_signed (mmod & 7) || (mmod >> 3);
      i128 acc = ((i128) (sgn ? (i128) (int8_t) accs[k][0] : (i128) (u8) accs[k][0]) << 64) | ((i128) accs[k][1] << 32) | accs[k][2];
      u32 eax0 = 0x5a;
      if (MM) {
        i128 p = m_prod (mmod, x, y, 1);
        if (P) { er[dst & ~1] = (u32) (u64) p; er[dst | 1] = (u32) ((u64) p >> 32); }
        else er[dst] = m_to32 (mmod, p, rm);
      } else {
        if (op0 != 3) {
          i128 p = m_prod (mmod, x, y, 0);
          acc = op0 == 0 ? p : op0 == 1 ? acc + p : acc - p;
          acc = sgn ? m_clamp (acc, -((i128) 1 << 71), ((i128) 1 << 71) - 1) : m_clamp (acc, 0, ((i128) 1 << 72) - 1);
          eax0 = 0;
        }
        if (w0 && P) { u64 v = m_to64 (mmod, acc); er[dst & ~1] = (u32) v; er[dst | 1] = (u32) (v >> 32); }
        else if (w0) er[dst] = m_to32 (mmod, acc, rm);
      }
      u32 eaw0 = (u32) acc, eaw1 = (u32) (acc >> 32), eax1 = (u32) (acc >> 64) & 0xff;
      if (MM) { eaw0 = accs[k][2]; eaw1 = accs[k][1]; eax1 = accs[k][0]; }
      int ok = 1;
      for (int r = 0; r < 8; r++) if (DREG (r) != er[r]) ok = 0;
      if (AWREG (0) != eaw0 || AWREG (1) != eaw1 || (AXREG (1) & 0xff) != eax1 || (AXREG (0) & 0xff) != eax0) ok = 0;
      cases++;
      if (!ok) {
        bad++;
        static int seen_form[16][2][2][4][2];
        if (!seen_form[mmod][MM][P][op0][w0]++ && shown++ < 40) {
          printf ("mult32 mismatch: %04x %04x mmod %d MM %d P %d op0 %d w0 %d dst %d x %08x y %08x acc %02x:%08x:%08x rnd %d\n",
                  w[0], w[1], mmod, MM, P, op0, w0, dst, x, y, accs[k][0], accs[k][1], accs[k][2], rm);
          for (int r = 0; r < 8; r++) if (DREG (r) != er[r]) printf ("   R%d core %08x model %08x\n", r, DREG (r), er[r]);
          printf ("   A1:0 core %02x:%08x:%08x model %02x:%08x:%08x  A0.X core %02x model %02x\n", AXREG (1) & 0xff,
                  AWREG (1), AWREG (0), eax1, eaw1, eaw0, AXREG (0) & 0xff, eax0);
        }
      }
    }
  }
  printf ("mult32: %llu cases, %llu mismatches\n", (unsigned long long) cases, (unsigned long long) bad);
  return bad != 0;
}

/* ------------------------------------------------------------------ the boot ROM's library against rom.c */

enum kind { K_F1, K_F2, K_FCMP, K_I2F, K_U2F, K_F2I, K_F2FR, K_FR16, K_F2D, K_U64F, K_DIV, K_DIVMOD, K_DIV64, K_MUL64,
            K_SHR64, K_FPTR, K_MEMCPY, K_MEMSET, K_MEMCHR, K_MEMCMP, K_STRCMP, K_STRNCMP, K_STRCPY, K_STRNCPY,
            K_STRCHR, K_STRCAT, K_STRSTR, K_STRPBRK, K_SWITCH, K_FDTEST, K_FDSCALE, K_FDNORM, K_ATOMIC8, K_TANFR,
            K_SKIP };
/* the domain random float inputs are drawn from */
enum dom { D_ANY, D_POS, D_UNIT, D_TRIG, D_EXP, D_SMALLINT };
struct fspec { u32 addr; enum kind kind; enum dom dom; };
static const struct fspec specs[] = {
  { 0x040218e2, K_F2, D_ANY }, { 0x040218e0, K_F2, D_ANY }, { 0x04021ac0, K_F2, D_ANY }, { 0x040219e4, K_F2, D_ANY },
  { 0x04021854, K_I2F }, { 0x040218a0, K_U2F }, { 0x04020fd8, K_F2I }, { 0x0402101c, K_F2I },
  { 0x04021310, K_F2FR }, { 0x040212cc, K_F2FR }, { 0x04021bdc, K_FR16 },
  { 0x040217d0, K_FCMP, D_ANY }, { 0x040217fc, K_FCMP, D_ANY },
  { 0x0401a450, K_F1, D_POS }, { 0x0401a76c, K_F1, D_POS }, { 0x04016a40, K_F1, D_EXP }, { 0x04015188, K_F1, D_TRIG },
  { 0x0401cfb8, K_F1, D_TRIG }, { 0x0401d7e0, K_F1, D_POS }, { 0x04017760, K_F2, D_ANY }, { 0x0401adec, K_FPTR, D_ANY },
  { 0x04010d54, K_F1, D_UNIT }, { 0x040175a4, K_F1, D_ANY }, { 0x04011354, K_F2, D_ANY }, { 0x04017868, K_FPTR, D_ANY },
  { 0x04020f84, K_F2D }, { 0x0402173c, K_U64F },
  { 0x0402058c, K_DIV }, { 0x04020610, K_DIV }, { 0x0402279c, K_DIV }, { 0x0402287c, K_DIV },
  { 0x04020b84, K_DIVMOD }, { 0x04020a70, K_DIVMOD }, { 0x04020b22, K_DIV64 }, { 0x04020c02, K_DIV64 },
  { 0x04022340, K_SHR64 }, { 0x040224a2, K_MUL64 },
  { 0x04020218, K_MEMCPY }, { 0x04022ea8, K_MEMSET }, { 0x04023048, K_MEMCHR }, { 0x04023068, K_MEMCMP },
  { 0x040231b4, K_STRCMP }, { 0x040232b4, K_STRNCMP }, { 0x04023238, K_STRCPY }, { 0x040232e4, K_STRNCPY },
  { 0x0402319c, K_STRCHR }, { 0x04023384, K_STRCHR }, { 0x04023174, K_STRCAT }, { 0x040233c4, K_STRSTR },
  { 0x04023364, K_STRPBRK }, { 0x040201c4, K_MEMCPY }, { 0x04022a84, K_SWITCH },
  { 0x04000054, K_SKIP }, { 0x04000048, K_SKIP },
  { 0x0401d8e4, K_TANFR }, { 0x04022e6c, K_FDTEST }, { 0x04023434, K_FDSCALE }, { 0x04023564, K_FDNORM },
  { 0x040230c4, K_MEMCPY },
};

#define T_BUF 0x8fe00000u     /* the test's memory: 64 KiB of buffers */
#define T_STACK 0x8ff00000u   /* its stack, growing down */
#define T_RET 0x8ff80000u     /* the return address a call is given */
#define T_SW 0x8ff90000u      /* switch targets */
static u8 buf0[0x10000];

static const u32 fedge[] = { 0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x007fffff, 0x807fffff, 0x00800000,
  0x80800000, 0x3f800000, 0xbf800000, 0x3f000000, 0x40000000, 0x40400000, 0x3fc00000, 0x40490fdb, 0xc0490fdb,
  0x3fc90fdb, 0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0xffc00000, 0x7fffffff,
  0x4b000000, 0x4b7fffff, 0x4f000000, 0x4f800000, 0xcf000000, 0xcf000001, 0x3effffff, 0x3f000001, 0x0dabcdef,
  0x7e000000, 0x00400000, 0x3f7fffff, 0x3f800001, 0x46fffe00, 0x47000000, 0xc7000000, 0x42c80000, 0x461c4000,
  0x5f000000, 0xdf000000, 0x5f800000, 0x3e800000, 0xbe800000 };
#define NFE (sizeof fedge / sizeof fedge[0])
static const u32 iedge[] = { 0, 1, 2, 3, 7, 10, 28, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, 0xfffffffe,
  0xfffffff6, 0x00010000, 0x0000ffff, 0x00ffffff, 0x01000000, 0x01000001, 0x12345678, 0xedcba988, 0x3b9aca00,
  0x00800001, 0x7fffff80, 0x55555555 };
#define NIE (sizeof iedge / sizeof iedge[0])

static float f_rand (enum dom d)
{
  u32 r = rnd32 ();
  float u = (float) (r >> 8) / 16777216.0f;     /* [0, 1) */
  switch (d) {
  case D_POS: return ldexpf (0.5f + u / 2, (int) (rnd32 () % 80) - 40);
  case D_UNIT: return 2 * u - 1;
  case D_TRIG: { int s = rnd32 () % 4; float k = s == 0 ? 4 : s == 1 ? 40 : s == 2 ? 4000 : 400000; return (2 * u - 1) * k; }
  case D_EXP: return (2 * u - 1) * 100;
  case D_SMALLINT: return (float) (int) ((2 * u - 1) * 100000);
  default: {
    int s = rnd32 () % 3;
    if (s == 0) { u32 w = rnd32 (); float f; memcpy (&f, &w, 4); return f; }            /* any bits */
    float m = (rnd32 () & 1 ? -1 : 1) * (0.5f + u / 2);
    return ldexpf (m, s == 1 ? (int) (rnd32 () % 60) - 30 : (int) (rnd32 () % 250) - 125);
  }
  }
}
static u32 fw (float f) { u32 w; memcpy (&w, &f, 4); return w; }
static float wf (u32 w) { float f; memcpy (&f, &w, 4); return f; }

/* the state a call starts from: the same for both sides */
struct call { u32 r[8], p[6]; u8 mem[0x10000]; };
struct result { u32 r0, r1, cc, pc; int status; u32 memhash; u32 out[4]; };
static struct call cs;

static void state_load (void)
{
  memset (&cpu->state, 0, sizeof cpu->state);
  for (int i = 0; i < 8; i++) DREG (i) = cs.r[i];
  for (int i = 0; i < 6; i++) PREG (i) = cs.p[i];
  SPREG = T_STACK; FPREG = T_STACK;
  cec.ipend = IVG15_B; cec.imask = 0;
  mem_write_buf (T_BUF, cs.mem, sizeof cs.mem);
}
static u32 mem_hash (void)
{
  u32 h = 2166136261u;
  mem_read_buf (T_BUF, buf0, sizeof buf0);
  for (u32 i = 0; i < sizeof buf0; i++) h = (h ^ buf0[i]) * 16777619u;
  return h;
}
static void result_take (struct result *r, int status)
{
  r->r0 = DREG (0); r->r1 = DREG (1); r->cc = CCREG; r->pc = PCREG; r->status = status;
  r->memhash = mem_hash ();
  for (int i = 0; i < 4; i++) r->out[i] = mem_read32 (T_BUF + 4 * i);
}
static void run_hle (u32 addr, struct result *r)
{
  state_load ();
  RETSREG = T_RET; PCREG = addr;
  rom_hle_call (addr);
  result_take (r, 0);
}
static void run_rom (u32 addr, struct result *r)
{
  state_load ();
  int st = emu_call (addr, T_RET, 2000000);
  result_take (r, st);
}

/* the inputs of one call, by kind: n = the case number (the edge cases first) */
static int setup (const struct fspec *s, int n, int nrand)
{
  memset (&cs, 0, sizeof cs);
  for (int i = 0; i < 8; i++) cs.r[i] = 0xdead0000 + i;
  for (int i = 0; i < 6; i++) cs.p[i] = 0xbeef0000 + i;
  for (u32 i = 0; i < sizeof cs.mem; i++) cs.mem[i] = (u8) (i * 7 + 3);
  int edge2 = NFE * NFE, edge1 = NFE, iedge2 = NIE * NIE;
  switch (s->kind) {
  case K_F1:
    if (n < edge1) cs.r[0] = fedge[n]; else if (n < edge1 + nrand) cs.r[0] = fw (f_rand (s->dom)); else return 0;
    return 1;
  case K_F2: case K_FCMP:
    if (n < edge2) { cs.r[0] = fedge[n / NFE]; cs.r[1] = fedge[n % NFE]; }
    else if (n < edge2 + nrand) { cs.r[0] = fw (f_rand (s->dom)); cs.r[1] = fw (n & 1 ? f_rand (s->dom) : f_rand (D_ANY)); }
    else return 0;
    return 1;
  case K_I2F: case K_U2F:
    if (n < (int) NIE) cs.r[0] = iedge[n];
    else if (n < (int) NIE + nrand) { u32 x = rnd32 (); cs.r[0] = n & 1 ? x : x >> (rnd32 () % 32); }
    else return 0;
    return 1;
  case K_F2I: case K_F2FR: case K_F2D:
    if (n < edge1) cs.r[0] = fedge[n];
    else if (n < edge1 + nrand) cs.r[0] = fw (n & 1 ? f_rand (D_ANY) : f_rand (D_SMALLINT) / (n & 2 ? 1 : 65536.0f));
    else return 0;
    return 1;
  case K_FR16: case K_TANFR:
    if (n < (int) NIE) cs.r[0] = iedge[n];
    else if (n < (int) NIE + nrand) cs.r[0] = rnd32 ();
    else return 0;
    if (s->kind == K_FR16 && (n & 1)) cs.r[0] = (u32) (int) (short) cs.r[0];
    return 1;
  case K_U64F:
    if (n < iedge2) { cs.r[0] = iedge[n / NIE]; cs.r[1] = iedge[n % NIE]; }
    else if (n < iedge2 + nrand) { cs.r[0] = rnd32 (); cs.r[1] = rnd32 () >> (rnd32 () % 33 & 31); }
    else return 0;
    return 1;
  case K_DIV: case K_DIVMOD:
    if (n < iedge2) { cs.r[0] = iedge[n / NIE]; cs.r[1] = iedge[n % NIE]; }
    else if (n < iedge2 + nrand) { cs.r[0] = rnd32 () >> (rnd32 () % 32); cs.r[1] = rnd32 () >> (rnd32 () % 32); if (n & 1) cs.r[0] = -cs.r[0]; if (n & 2) cs.r[1] = -cs.r[1]; }
    else return 0;
    return 1;
  case K_DIV64: case K_MUL64:
    if (n < iedge2) { cs.r[0] = iedge[n / NIE]; cs.r[1] = iedge[(n / NIE + 3) % NIE]; cs.r[2] = iedge[n % NIE]; cs.r[3] = n & 1 ? 0 : iedge[(n + 5) % NIE]; }
    else if (n < iedge2 + nrand) { for (int i = 0; i < 4; i++) cs.r[i] = rnd32 (); if (n & 1) cs.r[3] = 0; if (n & 2) cs.r[1] = 0; if (n & 4) cs.r[2] >>= rnd32 () % 32; }
    else return 0;
    return 1;
  case K_SHR64:
    if (n < 64 * 3) { cs.r[0] = 0x89abcdef; cs.r[1] = n < 64 ? 0x01234567 : n < 128 ? 0xfedcba98 : 0x80000000; cs.r[2] = n % 64; }
    else if (n < 64 * 3 + nrand) { cs.r[0] = rnd32 (); cs.r[1] = rnd32 (); cs.r[2] = rnd32 () % 70; }
    else return 0;
    return 1;
  case K_FPTR:
    if (n < edge1) cs.r[0] = fedge[n]; else if (n < edge1 + nrand) cs.r[0] = fw (f_rand (s->dom)); else return 0;
    cs.r[1] = T_BUF;
    return 1;
  case K_MEMCPY: case K_MEMSET: case K_MEMCHR: case K_MEMCMP: {
    if (n >= 200 + nrand / 10) return 0;
    u32 len = n < 200 ? n % 70 : rnd32 () % 600;
    u32 a = T_BUF + 0x100 + rnd32 () % 64, b = T_BUF + 0x2000 + rnd32 () % 64;
    if (s->kind == K_MEMCPY && (n % 5) == 4) b = a + (rnd32 () % 40) - 20;         /* overlapping */
    for (u32 i = 0; i < 0x1000; i++) cs.mem[0x2000 + i] = cs.mem[0x100 + i] = (u8) (rnd32 () % 4 ? rnd32 () : 0);
    if (s->kind == K_MEMCMP && len && (n & 1)) cs.mem[b - T_BUF + rnd32 () % len] ^= 1 + rnd32 () % 255;
    if (s->kind == K_MEMCMP && len && (n & 3) == 2) cs.mem[b - T_BUF + len - 1] = 0x80;
    cs.r[0] = a; cs.r[1] = s->kind == K_MEMCPY || s->kind == K_MEMCMP ? b : (n & 1 ? rnd32 () : rnd32 () & 0xff); cs.r[2] = len;
    if (s->kind == K_MEMCHR && len) cs.r[1] = cs.mem[a - T_BUF + rnd32 () % len] | (n & 2 ? 0x100 : 0);
    return 1;
  }
  case K_STRCMP: case K_STRNCMP: case K_STRCPY: case K_STRNCPY: case K_STRCHR: case K_STRCAT: case K_STRSTR: case K_STRPBRK: {
    if (n >= 300 + nrand / 10) return 0;
    u32 la = rnd32 () % 40, lb = rnd32 () % 40;
    u32 a = T_BUF + 0x100 + rnd32 () % 16, b = T_BUF + 0x2000 + rnd32 () % 16;
    for (u32 i = 0; i < la; i++) cs.mem[a - T_BUF + i] = (u8) (1 + rnd32 () % (n & 1 ? 255 : 4));
    cs.mem[a - T_BUF + la] = 0;
    if (n & 2) { lb = la; memcpy (&cs.mem[b - T_BUF], &cs.mem[a - T_BUF], la + 1); if (la && (n & 4)) cs.mem[b - T_BUF + rnd32 () % la] ^= 0x81; }
    else { for (u32 i = 0; i < lb; i++) cs.mem[b - T_BUF + i] = (u8) (1 + rnd32 () % (n & 1 ? 255 : 4)); cs.mem[b - T_BUF + lb] = 0; }
    if (s->kind == K_STRSTR && la > 4 && (n & 8)) { u32 o = rnd32 () % (la - 3), l = 1 + rnd32 () % 3; memcpy (&cs.mem[b - T_BUF], &cs.mem[a - T_BUF + o], l); cs.mem[b - T_BUF + l] = 0; }
    if (s->kind == K_STRPBRK && (n & 8)) { lb = 1 + rnd32 () % 4; cs.mem[b - T_BUF + lb] = 0; }
    cs.r[0] = a; cs.r[1] = b; cs.r[2] = rnd32 () % 50;
    if (s->kind == K_STRCPY || s->kind == K_STRNCPY) { cs.r[0] = b; cs.r[1] = a; }
    if (s->kind == K_STRCHR) cs.r[1] = la && (n & 1) ? cs.mem[a - T_BUF + rnd32 () % la] : (n & 2 ? 0 : rnd32 ());
    return 1;
  }
  case K_SWITCH: {
    if (n >= 200) return 0;
    u32 t = T_BUF + 0x400, cnt = 1 + n % 12;
    cs.mem[0x400] = cnt; cs.mem[0x401] = cs.mem[0x402] = cs.mem[0x403] = 0;
    u32 vs[12]; for (u32 i = 0; i < cnt; i++) vs[i] = i * 3 + n % 3 - (n & 4 ? 20 : 0);
    for (u32 i = 0; i < cnt; i++) for (u32 j = i + 1; j < cnt; j++) if (vs[j] < vs[i]) { u32 t = vs[i]; vs[i] = vs[j]; vs[j] = t; }
    for (u32 i = 0; i < cnt; i++) memcpy (&cs.mem[0x404 + 4 * i], &vs[i], 4);   /* ascending as unsigned numbers: the ROM's search expects it */
    u32 def = T_SW; memcpy (&cs.mem[0x404 + 4 * cnt], &def, 4);
    for (u32 i = 0; i < cnt; i++) { u32 v = T_SW + 0x10 * (i + 1); memcpy (&cs.mem[0x408 + 4 * cnt + 4 * i], &v, 4); }
    cs.p[0] = t; cs.r[0] = (u32) ((int) (n % 41) - 20);
    return 1;
  }
  case K_FDTEST: case K_FDSCALE: case K_FDNORM:
    if (n < edge1) { u32 w = fedge[n]; memcpy (&cs.mem[0], &w, 4); }
    else if (n < edge1 + nrand) { u32 w = n & 1 ? rnd32 () : fw (f_rand (D_ANY)); if (s->kind == K_FDNORM) w &= 0x807fffff; memcpy (&cs.mem[0], &w, 4); }
    else return 0;
    cs.r[0] = T_BUF; cs.r[1] = (u32) ((int) (rnd32 () % 80) - 40);
    if (n % 7 == 0) cs.r[1] = (u32) ((int) (rnd32 () % 600) - 300);
    return 1;
  case K_ATOMIC8:
    if (n >= 50) return 0;
    cs.r[0] = T_BUF + 0x40; cs.r[1] = T_BUF + 0x80; cs.r[2] = 5;
    return 1;
  default: return 0;
  }
}

/* what a function gives back, by kind, as text for the report */
static int outputs_differ (const struct fspec *s, struct result *h, struct result *r, int *nan_only)
{
  *nan_only = 0;
  if (r->status) return 1;
  switch (s->kind) {
  case K_FCMP: return h->cc != r->cc;
  case K_F2D: case K_U64F: case K_DIVMOD: case K_DIV64: case K_MUL64: case K_SHR64:
    if (s->kind == K_U64F) goto f32;
    return h->r0 != r->r0 || h->r1 != r->r1;
  case K_MEMCPY: case K_MEMSET: case K_MEMCHR: case K_MEMCMP: case K_STRCMP: case K_STRNCMP: case K_STRCPY:
  case K_STRNCPY: case K_STRCHR: case K_STRCAT: case K_STRSTR: case K_STRPBRK: case K_FDSCALE: case K_FDNORM:
  case K_ATOMIC8: case K_FPTR:
    if (s->kind == K_MEMCMP || s->kind == K_STRCMP || s->kind == K_STRNCMP)
      return ((int) h->r0 < 0) != ((int) r->r0 < 0) || (h->r0 == 0) != (r->r0 == 0) || h->memhash != r->memhash ? 1 : h->r0 != r->r0 ? 2 : 0;
    return h->r0 != r->r0 || h->memhash != r->memhash;
  case K_SWITCH: return h->pc != r->pc;
  case K_FDTEST: return h->r0 != r->r0;
  default:
  f32:
    if (h->r0 == r->r0) return 0;
    if (s->kind == K_F1 || s->kind == K_F2 || s->kind == K_I2F || s->kind == K_U2F || s->kind == K_FR16 || s->kind == K_U64F) {
      if (isnan (wf (h->r0)) && isnan (wf (r->r0))) { *nan_only = 1; return 1; }
    }
    return 1;
  }
}
static int fspecial (u32 w) { u32 e = (w >> 23) & 0xff; return e == 0 || e == 0xff; }   /* zero, denormal, Inf, NaN */
static int input_special (const struct fspec *s)
{
  switch (s->kind) {
  case K_F1: case K_F2I: case K_F2FR: case K_F2D: case K_FPTR: return fspecial (cs.r[0]);
  case K_F2: case K_FCMP: return fspecial (cs.r[0]) || fspecial (cs.r[1]);
  case K_DIV: case K_DIVMOD: return cs.r[1] == 0 || (cs.r[0] == 0x80000000 && cs.r[1] == 0xffffffff);
  case K_DIV64: return (cs.r[2] | cs.r[3]) == 0;
  case K_FDTEST: case K_FDSCALE: case K_FDNORM: { u32 w; memcpy (&w, cs.mem, 4); return fspecial (w); }
  default: return 0;
  }
}
static double ulps (u32 a, u32 b)
{
  float fa = wf (a), fb = wf (b);
  if (isnan (fa) || isnan (fb) || isinf (fa) || isinf (fb)) return 1e9;
  int32_t ia = (int32_t) a < 0 ? (int32_t) (0x80000000u - a) : (int32_t) a;
  int32_t ib = (int32_t) b < 0 ? (int32_t) (0x80000000u - b) : (int32_t) b;
  return fabs ((double) ia - (double) ib);
}

static int rom_compare (const char *rom, int nrand, const char *only)
{
  if (rom_map_file (rom)) return 2;
  int all_ok = 1;
  printf ("%-10s %-34s %7s %7s %7s  %s\n", "address", "rom.c's name", "cases", "differ", "NaNs", "worst / first differences");
  for (unsigned si = 0; si < sizeof specs / sizeof specs[0]; si++) {
    const struct fspec *s = &specs[si];
    if (only && strtoul (only, 0, 16) != s->addr) continue;
    if (s->kind == K_SKIP) { printf ("%08x %-34s  not compared (the ROM's OTP: the hardware, not modelled)\n", s->addr, rom_hle_name (s->addr)); continue; }
    int cases = 0, differ = 0, nans = 0, sign_only = 0, shown = 0, dspecial = 0, u1 = 0, u2 = 0, u3 = 0;
    double worst = 0;
    char ex[3][200] = { "", "", "" };
    for (int n = 0;; n++) {
      if (!setup (s, n, nrand)) break;
      struct result h, r;
      run_hle (s->addr, &h);
      run_rom (s->addr, &r);
      cases++;
      int nan_only;
      int d = outputs_differ (s, &h, &r, &nan_only);
      if (!d) continue;
      if (d == 2) { sign_only++; continue; }
      if (nan_only) {
        if (nans++ < 4 && getenv ("NANSHOW"))
          printf ("      NaN: in %08x %08x: rom.c %08x, ROM %08x\n", cs.r[0], cs.r[1], h.r0, r.r0);
        continue;
      }
      differ++;
      int sp = input_special (s);
      if (sp) dspecial++;
      if (!sp && (s->kind == K_F1 || s->kind == K_F2 || s->kind == K_FR16 || s->kind == K_I2F || s->kind == K_U2F || s->kind == K_FPTR)) {
        double u = ulps (h.r0, r.r0);
        if (u > worst) worst = u;
        if (u <= 1) u1++; else if (u <= 3) u2++; else u3++;
      }
      if (sp && shown >= 3) continue;
      if (shown < 3 && (!sp || shown < 1)) {
        snprintf (ex[shown], sizeof ex[0], "in %08x %08x %08x %08x: rom.c %08x %08x cc%d pc %08x, ROM %08x %08x cc%d pc %08x%s",
                  cs.r[0], cs.r[1], cs.r[2], cs.r[3], h.r0, h.r1, h.cc, h.pc, r.r0, r.r1, r.cc, r.pc,
                  r.status ? (r.status == 2 ? " (ROM ran on)" : " (ROM stopped)") : h.memhash != r.memhash ? " (memory differs)" : "");
        shown++;
      }
    }
    if (differ) all_ok = 0;
    printf ("%08x %-34s %7d %7d %7d", s->addr, rom_hle_name (s->addr), cases, differ, nans);
    if (sign_only) printf ("  (%d same sign, other value)", sign_only);
    if (dspecial) printf ("  special inputs %d", dspecial);
    if (u1 + u2 + u3) printf ("  ordinary: 1 ulp %d, 2-3 ulp %d, more %d (worst %.0f)", u1, u2, u3, worst);
    printf ("\n");
    for (int i = 0; i < shown; i++) printf ("      %s\n", ex[i]);
    fflush (stdout);
  }
  return !all_ok;
}

/* ------------------------------------------------------------------ CPLBs: a miss, a protection fault and a multiple
   hit raise what the hardware raises (src/emu.c, "CPLBs"), in user and supervisor mode, for loads, stores, fetches */
int emu_step_one (void);
void cplb_mode_sync (void);
static int selftest_cplb (void)
{
  int fails = 0;
  const u32 vec = 0x80001000, code = 0x80000000;
  cec.evt[3] = vec;
  /* data: D0 DDR 0x80000000 64 MiB all access; D1 0x84000000 64 MiB user read, supervisor write, no user write;
     D2 0x88000000 64 MiB all but DIRTY; instructions: I0 0x80000000 64 MiB; defaults: L1 open, system memory a miss */
  mmr_write (0x1fc00100, 4, 0x80000000); mmr_write (0x1fc00200, 4, 0x0008109d);
  mmr_write (0x1fc00104, 4, 0x84000000); mmr_write (0x1fc00204, 4, 0x00081095);
  mmr_write (0x1fc00108, 4, 0x88000000); mmr_write (0x1fc00208, 4, 0x0008101d);
  mmr_write (0x1fc01100, 4, 0x80000000); mmr_write (0x1fc01200, 4, 0x00081005);
  mmr_write (0x1fc00010, 4, 0xf00); mmr_write (0x1fc01010, 4, 0x300);
  mmr_write (0x1fc00004, 4, 0x207); mmr_write (0x1fc01004, 4, 0x207);
  struct { const char *what; int user, store; u32 addr; int cause; u32 entries; } t[] = {
    { "supervisor load, DDR covered", 0, 0, 0x80000100, 0, 0 },
    { "user load, read-only page", 1, 0, 0x84000100, 0, 0 },
    { "user store, read-only page: protection", 1, 1, 0x84000100, 0x23, 2 },
    { "supervisor store, read-only page for users", 0, 1, 0x84000100, 0, 0 },
    { "supervisor store, page not dirty: protection", 0, 1, 0x88000100, 0x23, 4 },
    { "load from L2, no entry: miss", 0, 0, 0x08000100, 0x26, 0 },
    { "user load from L1, the default", 1, 0, 0x11800010, 0, 0 },
    { "store to an MMR: not checked", 0, 1, 0x20001000, 0, 0 },
  };
  for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
    memset (&cpu->state, 0, sizeof cpu->state);
    cec.ipend = t[i].user ? 0 : IVG15_B;
    cplb_mode_sync ();
    mem_write16 (code, t[i].store ? 0x9300 : 0x9100);   /* [P0] = R0 or R0 = [P0] */
    mem_write16 (code + 2, 0);
    PREG (0) = t[i].addr; DREG (0) = 0x12345678; PCREG = code;
    mmr_store_set (0x1fc0000c, 0);
    int ex = emu_step_one ();
    int cause = EXCAUSE;
    u32 fa = mmr_store_get (0x1fc0000c), st = mmr_store_get (0x1fc00008);
    int ok = t[i].cause ? ex && cause == t[i].cause && PCREG == vec && RETXREG == code && fa == t[i].addr
                          && (st & 0xffff) == t[i].entries && ((st >> 16) & 1) == t[i].store && ((st >> 17) & 1) == !t[i].user
                        : !ex && PCREG == code + 2;
    printf ("%s %-48s exception %d cause %02x pc %08x fault address %08x status %08x\n", ok ? "PASS" : "FAIL", t[i].what, ex,
            cause, PCREG, fa, st);
    fails += !ok;
  }
  /* a multiple hit: D3 a 1 MiB page inside D0 */
  mmr_write (0x1fc0010c, 4, 0x80000000); mmr_write (0x1fc0020c, 4, 0x0005109d);
  memset (&cpu->state, 0, sizeof cpu->state); cec.ipend = IVG15_B; cplb_mode_sync ();
  mem_write16 (code, 0x9100);       /* R0 = [P0] */
  PREG (0) = 0x80000100; PCREG = code;
  int ex = emu_step_one (), ok = ex && (EXCAUSE) == 0x27 && (mmr_store_get (0x1fc00008) & 0xffff) == 9;
  printf ("%s %-48s exception %d cause %02x status %08x\n", ok ? "PASS" : "FAIL", "load in two entries: multiple hit", ex,
          EXCAUSE, mmr_store_get (0x1fc00008));
  fails += !ok;
  mmr_write (0x1fc0020c, 4, 0);
  /* a fetch from L2: no instruction entry, a miss; in user mode from DDR: allowed (I0 has UREAD) */
  memset (&cpu->state, 0, sizeof cpu->state); cec.ipend = IVG15_B; cplb_mode_sync ();
  PCREG = 0x08000100;
  ex = emu_step_one ();
  ok = ex && (EXCAUSE) == 0x2c && mmr_store_get (0x1fc0100c) == 0x08000100 && PCREG == vec;
  printf ("%s %-48s exception %d cause %02x fault address %08x\n", ok ? "PASS" : "FAIL", "fetch from L2, no entry: miss", ex,
          EXCAUSE, mmr_store_get (0x1fc0100c));
  fails += !ok;
  printf ("cplb: %d failure(s)\n", fails);
  return fails != 0;
}

/* ------------------------------------------------------------------ multi-issue: a slot's half-register load
   op1emu --self-test slots [ROUNDS]

   The rule tested: in a multi-issue instruction every part reads the registers as they were before the instruction,
   and each part writes the bits it names. A slot that loads Rn.L or Rn.H leaves the register's other half to whoever
   else writes it in the same instruction: slot 0's 32-bit operation, or the other slot's load of the other half.
   (Until 2026-11-28 the load wrote the whole register, its other half as before the instruction, after slot 0's
   result: slot 0's half was lost. The firmware's compiler pipelines loops on it: "Rn.H = Rn.L + Rm.L (NS) ||
   W[Pa ++ Pk] = Rn.H || Rn.L = W[Pb ++ Pk]" computes one element, stores the last and loads the next.)

   Part 1: each of the ten half-load forms (LDSTpmod: W[P], W[P ++ P]; dspLDST: W[I++], W[I--], W[I]; .L and .H),
   alone and in a multi-issue instruction, slot 0 MNOP or an add into the register's other half, the load in slot 1
   or slot 2, the other slot NOP, a store of the half slot 0 writes (it stores the old one) or a load of the other
   half; through the plain decoder and the decoded cache, against a model written from the rule.
   Part 2: such a loop (subtract one from a field of each of n records, one multi-issue instruction a record, a
   zero-trip loop setup) through the plain decoder, the decoded cache, the block engine and the JIT, against C. */
extern int emu_dcache, emu_jit;
int emu_guard (void (*fn) (void *), void *arg);
int bfin_fast_run (SIM_CPU *cpu);
void bfin_fast_flush (void);
static int sl_ret;
static void sl_go (void *a) { sl_ret = bfin_fast_run (cpu); }
#define SL_CODE 0x80100000u
#define SL_MEM 0x80200000u
static void sl_state (u32 *r)
{
  memset (&cpu->state, 0, sizeof cpu->state);
  cec.ipend = IVG15_B;
  for (int i = 0; i < 8; i++) DREG (i) = r[i] = rnd32 ();
}
static int selftest_slots (int rounds)
{
  long cases = 0, bad = 0;
  int shown = 0;
  enum { REG = 3, SRC = 6 };
  /* part 1 */
  for (int dc = 0; dc < 2; dc++)
  for (int form = 0; form < 5; form++)
  for (int h = 1; h <= 2; h++)
  for (int shape = 0; shape < 9; shape++)
  for (int round = 0; round < rounds; round++) {
    /* shape 0: alone; 1-3 slot 0 MNOP, 4-6 slot 0 the add into the other half: the load in slot 1 (slot 2 NOP), in
       slot 2 (slot 1 NOP), in slot 2 (slot 1 the store); 7 MNOP, the load in slot 1, the other half's load in slot 2;
       8 the same, the two slots exchanged */
    int o = 3 - h;                                     /* the other half */
    u16 load = form == 0 ? 0x8000 | h << 9 | REG << 6 | 1 << 3 | 1          /* Rn.h = W[P1] */
             : form == 1 ? 0x8000 | h << 9 | REG << 6 | 5 << 3 | 1          /* Rn.h = W[P1 ++ P5] */
             : 0x9c00 | (form - 2) << 7 | h << 5 | 1 << 3 | REG;            /* Rn.h = W[I1++], W[I1--], W[I1] */
    u16 store = 0x8800 | o << 9 | REG << 6 | 5 << 3 | 0;                    /* W[P0 ++ P5] = Rn.o */
    u16 load2 = 0x9c00 | 2 << 7 | o << 5 | 3 << 3 | REG;                    /* Rn.o = W[I3] */
    int add = shape >= 4 && shape <= 6;
    u16 w[4] = { 0xc803, 0x1800, 0, 0 };
    if (add) { w[0] = 0xcc02 | (o == 2) << 5; w[1] = REG << 9 | REG << 3 | SRC; }   /* Rn.o = Rn.L + Rm.L (NS) */
    int k = shape == 0 ? 0 : (shape - 1) % 3;
    if (shape == 0) { w[0] = load; w[1] = 0; }
    else if (shape == 7) { w[2] = load; w[3] = load2; }
    else if (shape == 8) { w[2] = load2; w[3] = load; }
    else if (k == 0) w[2] = load;
    else { w[3] = load; if (k == 2) w[2] = store; }
    u32 r[8], p0 = SL_MEM + 0x100, p1 = SL_MEM + 0x200, i1 = SL_MEM + 0x300, i3 = SL_MEM + 0x400;
    sl_state (r);
    PREG (0) = p0; PREG (1) = p1; PREG (5) = 6; IREG (1) = i1; IREG (3) = i3;
    u16 m1 = rnd32 (), mi1 = rnd32 (), mi3 = rnd32 (), m0 = rnd32 ();
    mem_write16 (p0, m0); mem_write16 (p1, m1); mem_write16 (i1, mi1); mem_write16 (i3, mi3);
    for (int i = 0; i < 4; i++) mem_write16 (SL_CODE + 2 * i, w[i]);
    mem_write16 (SL_CODE + 8, 0);
    PCREG = SL_CODE;
    emu_dcache = dc;
    int ex = emu_step_one ();
    /* the model */
    u32 e = r[REG], old = r[REG];
    u16 half[3] = { 0, (u16) old, (u16) (old >> 16) };
    if (add) half[o] = (u16) ((u16) old + (u16) r[SRC]);
    half[h] = form < 2 ? m1 : mi1;
    if (shape >= 7) half[o] = mi3;
    e = (u32) half[2] << 16 | half[1];
    u32 ep0 = p0, ep1 = p1 + (form == 1 ? 6 : 0), ei1 = i1 + (form == 2 ? 2 : form == 3 ? -2 : 0);
    u16 em0 = m0;
    if (shape != 0 && shape < 7 && k == 2) { em0 = o == 2 ? (u16) (old >> 16) : (u16) old; ep0 += 6; }
    int ok = !ex && DREG (REG) == e && PREG (0) == ep0 && PREG (1) == ep1 && IREG (1) == ei1 && IREG (3) == i3
             && mem_read16 (p0) == em0 && PCREG == SL_CODE + (shape ? 8 : 2);
    for (int i = 0; i < 8; i++) if (i != REG && DREG (i) != r[i]) ok = 0;
    cases++;
    if (!ok) {
      bad++;
      if (shown++ < 12)
        printf ("FAIL %s form %d .%c shape %d: %04x %04x %04x %04x  R%d %08x -> %08x, the rule gives %08x; stored %04x (%04x)%s\n",
                dc ? "cached" : "plain", form, h == 1 ? 'L' : 'H', shape, w[0], w[1], w[2], w[3], REG, old, DREG (REG), e,
                mem_read16 (p0), em0, ex ? "; an exception" : "");
    }
  }
  printf ("slots, part 1: %ld cases (5 forms x 2 halves x 9 shapes x 2 decoders x %d states), %ld wrong\n", cases, rounds, bad);
  /* part 2: the loop. P1 reads and P0 writes the records' first field (records of 6 bytes), P2 = n - 2 */
  static const u16 prog[] = {
    0x8000 | 1 << 9 | REG << 6 | 5 << 3 | 1,                     /* Rn.L = W[P1 ++ P5]: the first field */
    0xc422, REG << 9 | REG << 3 | SRC,                           /* Rn.H = Rn.L + Rm.L (NS) */
    0x8000 | 1 << 9 | REG << 6 | 5 << 3 | 1,                     /* the second */
    0xe0a2, 2 << 12 | 1 << 10 | 2,                               /* a loop of P2 trips, none when P2 is 0: one instruction */
    0xcc22, REG << 9 | REG << 3 | SRC, 0x8800 | 2 << 9 | REG << 6 | 5 << 3 | 0, 0x8000 | 1 << 9 | REG << 6 | 5 << 3 | 1,
    0xcc22, REG << 9 | REG << 3 | SRC, 0x8800 | 2 << 9 | REG << 6 | 5 << 3 | 0, 0x0000,
    0x8800 | 2 << 9 | REG << 6 | 0 << 3 | 0,                     /* W[P0] = Rn.H: the last */
    0x2000 };                                                    /* a jump to itself */
  enum { NP = sizeof prog / sizeof prog[0], MAXN = 40 };
  static const char *const eng[4] = { "plain", "cached", "block engine", "JIT" };
  long cases2 = 0, bad2 = 0;
  for (int i = 0; i < NP; i++) mem_write16 (SL_CODE + 0x1000 + 2 * i, prog[i]);
  for (int i = NP; i < NP + 8; i++) mem_write16 (SL_CODE + 0x1000 + 2 * i, 0);
  bfin_fast_flush ();
  for (int e = 0; e < 4; e++)
  for (int round = 0; round < 4 * rounds + 40; round++) {
    int n = 2 + rnd32 () % (MAXN - 1);
    if (round < 4) n = 2 + round;
    u16 rec[3 * (MAXN + 2)], want[3 * (MAXN + 2)];
    for (int i = 0; i < 3 * (MAXN + 2); i++) want[i] = rec[i] = rnd32 ();
    if (round & 1) for (int i = 0; i < MAXN + 2; i++) want[3 * i] = rec[3 * i] = rnd32 () % 4;   /* small counts, 0 too */
    for (int i = 1; i <= n; i++) want[3 * i] = (u16) (rec[3 * i] - 1);
    for (int i = 0; i < 3 * (MAXN + 2); i++) mem_write16 (SL_MEM + 0x1000 + 2 * i, rec[i]);
    u32 r[8];
    sl_state (r);
    DREG (SRC) = (r[SRC] & 0xffff0000) | 0xffff;
    PREG (0) = PREG (1) = SL_MEM + 0x1000 + 6; PREG (2) = n - 2; PREG (5) = 6;
    PCREG = SL_CODE + 0x1000;
    const u32 end = SL_CODE + 0x1000 + 2 * (NP - 1);
    int ex = 0;
    emu_dcache = e != 0; emu_jit = e == 3;
    if (e < 2) { for (int g = 0; g < 4000 && PCREG != end && !ex; g++) ex = emu_step_one (); }
    else {
      emu_insns = 1;
      for (int g = 0; g < 100000 && !ex; g++) {
        int q = emu_guard (sl_go, 0);
        if (q) { ex = 1; break; }
        if (sl_ret == 0) break;
        if (sl_ret == 2) { ex = 1; break; }
        ex = emu_step_one (); emu_insns++;
      }
    }
    int ok = !ex && PCREG == end;
    for (int i = 0; i < 3 * (MAXN + 2); i++) if (mem_read16 (SL_MEM + 0x1000 + 2 * i) != want[i]) ok = 0;
    cases2++;
    if (!ok) {
      bad2++;
      if (shown++ < 20) {
        printf ("FAIL the loop, %s, %d records%s: first fields", eng[e], n, ex ? " (an exception or a stop)" : "");
        for (int i = 1; i <= n && i <= 8; i++) printf (" %04x->%04x(%04x)", rec[3 * i], mem_read16 (SL_MEM + 0x1000 + 6 * i), want[3 * i]);
        printf ("\n");
      }
    }
  }
  printf ("slots, part 2: the loop, %ld runs (2 to %d records; plain, cached, block engine, JIT), %ld wrong\n", cases2, MAXN, bad2);
  printf ("slots: %s\n", bad + bad2 ? "FAILED" : "all right");
  return bad + bad2 != 0;
}

/* --self-test rnd: the five rounding forms of dsp32alu (Rn.L/H = Ra +/- Rb (RND12), (RND20); Rn.L/H = Ra (RND)) at
   the edges of their overflow tests (Rb 0x80000000, Ra near 0x7fffffff and the like), alone and as the first of a
   multi-issue instruction, through each engine: plain (--no-fast --no-dcache), cached (--no-fast), the block engine
   (--no-jit) and the JIT. Each answer (R0, the other registers, AZ AN V VS) is checked against a model written here
   in unsigned arithmetic, so it holds whatever the compiler does with a signed overflow: GDB's RND12 code tests a
   sum's sign after an add that can overflow, which gcc without -fwrapv folds away (docs/PORTING.md). The model
   follows GDB's code (core/bfin-sim.c), not the hardware: a check of the build, not of the instruction set. */
static u32 rn_asr (u32 v, int n) { return v & 0x80000000u ? ~(~v >> n) : v >> n; }
static void rn_model (int form, u32 a, u32 b, u32 *res16, int *ov)
{
  u32 res;
  if (form < 2) {                                        /* RND12, add (0) or subtract (1) */
    if (form == 1) b = b == 0x80000000u ? 0x7fffffffu : 0u - b;
    int s1 = a >> 31, s2 = b >> 31;
    res = a + b;
    int r1 = res >> 31;
    res += 0x800;
    int r2 = res >> 31;
    u32 sr = rn_asr (res, 27);
    if ((!(s1 ^ s2) && (s1 ^ r1)) || (!s1 && !s2 && r2) || (sr != 0 && sr != 0xffffffffu)) {
      res = s1 && s2 ? 0x80000000u : !s1 && !s2 ? 0x7fffffffu : r1 ? 0x80000000u : 0x7fffffffu;
      *ov = 1;
    } else { *ov = 0; res <<= 4; }
    res = rn_asr (res, 16);
  } else if (form < 4) {                                 /* RND20, add (2) or subtract (3) */
    if (form == 3) b = 0u - b;
    res = rn_asr (a, 4) + rn_asr (b, 4) + (((a & 0xf) + (b & 0xf)) >> 4);
    res += 0x8000;
    res >>= 16;
    *ov = 0;
  } else {                                               /* RND */
    int sb = a >> 31;
    res = a + 0x8000;
    int sa = res >> 31;
    if ((rn_asr (res, 16)) && sb != sa) { *ov = 1; res = sb ? 0x8000 : 0x7fff; }
    else { *ov = 0; res = rn_asr (res, 16); }
  }
  *res16 = res;
}
static int selftest_rnd (void)
{
  /* the JIT compiles a block the first time it runs, and a block of one instruction */
  setenv ("OP1EMU_JIT_THRESH", "1", 1); setenv ("OP1EMU_JIT_MINRUN", "1", 1); setenv ("OP1EMU_JIT_MINNAT", "1", 1);
  static const char *const name[5] = { "RND12 +", "RND12 -", "RND20 +", "RND20 -", "RND" };
  static const char *const eng[4] = { "plain", "cached", "block engine", "JIT" };
  u32 ra[512], rb[64];
  int na = 0, nb = 0;
  static const u32 bases[] = { 0x7fffffff, 0x80000000, 0x00000000, 0xffffffff, 0x77fff800, 0x7ffff800, 0x88000800,
                               0x80000800, 0x07fff800, 0xf8000800, 0x00007fff, 0xffff8000 };
  for (unsigned i = 0; i < sizeof bases / sizeof bases[0]; i++)
    for (int d = -12; d <= 12; d++) ra[na++] = bases[i] + d;
  for (int k = 0; k < 160; k++) ra[na++] = 0x7fffffffu - (rnd32 () & 0x0fffffff);
  for (int k = 0; k < 40; k++) ra[na++] = rnd32 () << 16 | rnd32 ();
  static const u32 bb[] = { 0x80000000, 0x80000001, 0x7fffffff, 0x7ffffffe, 0, 1, 0xffffffff, 0x800, 0x7ff, 0xfffff800,
                            0xfffff7ff, 0x8000, 0x7fff, 0xffff8000, 0x08000000, 0xf8000000, 0x80000800, 0x7ffff800 };
  for (unsigned i = 0; i < sizeof bb / sizeof bb[0]; i++) rb[nb++] = bb[i];
  long cases = 0, bad = 0, plainpath = 0, cov = 0;
  long bad_e[4] = { 0 };
  int shown = 0, prog = 0;
  for (int form = 0; form < 5; form++)
  for (int hl = 0; hl < 2; hl++)
  for (int multi = 0; multi < 2; multi++) {
    int aopcde = form == 4 ? 12 : 5, aop = form == 4 ? 3 : form, x = form == 2 || form == 3;
    u16 w[4] = { (u16) (0xc400 | multi << 11 | hl << 5 | aopcde), (u16) (aop << 14 | x << 12 | 0 << 9 | 1 << 3 | 2), 0, 0 };
    /* each program at its own address: the instruction, then a jump to itself */
    u32 code = SL_CODE + 0x2000 + 0x40 * prog++, len = multi ? 8 : 4, end = code + len;
    for (int i = 0; i < 4; i++) mem_write16 (code + 2 * i, w[i]);
    mem_write16 (code + (multi ? 8 : 4), 0x2000);
    for (int e = 0; e < 4; e++)
    for (int ia = 0; ia < na; ia++)
    for (int ib = 0; ib < (form == 4 ? 1 : nb); ib++) {
      u32 a = ra[ia], b = rb[ib], want16;
      int ov;
      rn_model (form, a, b, &want16, &ov);
      u32 r[8];
      memset (&cpu->state, 0, sizeof cpu->state);
      cec.ipend = IVG15_B;
      for (int i = 0; i < 8; i++) DREG (i) = r[i] = 0x01010101u * (i + 1);
      DREG (0) = r[0] = 0xdeadbeef; DREG (1) = r[1] = a; DREG (2) = r[2] = b;
      PCREG = code;
      int ex = 0;
      emu_dcache = e != 0; emu_jit = e == 3;
      if (ia == 0 && ib == 0) bfin_fast_flush ();   /* each engine builds its own blocks (the JIT counts them then) */
      if (e < 2) ex = emu_step_one ();
      else {
        for (int g = 0; g < 8 && !ex; g++) {
          emu_insns = 0x10000 - 3;           /* back after a few instructions: the 65536th */
          int q = emu_guard (sl_go, 0);
          if (q || sl_ret == 2) { ex = 1; break; }
          if (sl_ret == 0) break;
          plainpath++; ex = emu_step_one ();
        }
      }
      u32 e0 = hl ? (want16 << 16 | (r[0] & 0xffff)) : ((r[0] & 0xffff0000u) | (want16 & 0xffff));
      /* the flags as GDB's code sets them: AZ from the whole result; AN from bit 15, but for RND from the sign of
         the 32-bit result (its saturated 0x8000 a positive int: AN clear) */
      int az = want16 == 0;
      int an = form == 4 ? (!ov && (want16 >> 31)) : (want16 & 0x8000) != 0;
      int ok = !ex && DREG (0) == e0 && PCREG == end
               && ASTATREG (az) == (u32) az && ASTATREG (an) == (u32) an && ASTATREG (v) == (u32) ov && ASTATREG (vs) == (u32) ov;
      for (int i = 1; i < 8; i++) if (DREG (i) != r[i]) ok = 0;
      cases++; cov += ov;
      if (!ok) {
        bad++; bad_e[e]++;
        if (shown++ < 16)
          printf ("FAIL %s, %s, %s%s: %04x %04x  Ra %08x Rb %08x: R0 %08x (the model %08x) AZ %d AN %d V %d VS %d (%d %d %d %d)%s\n",
                  name[form], eng[e], hl ? "H" : "L", multi ? ", multi-issue" : "", w[0], w[1], a, b, DREG (0), e0,
                  (int) ASTATREG (az), (int) ASTATREG (an), (int) ASTATREG (v), (int) ASTATREG (vs), az, an, ov, ov,
                  ex ? "; an exception or a stop" : "");
      }
    }
  }
  extern void bfin_jit_stats (void);
  bfin_jit_stats ();                         /* (OP1EMU_FAST_STATS=1: what the JIT compiled, on stderr) */
  printf ("rnd: %ld cases (5 forms x 2 halves x alone and multi-issue x 4 engines; %ld overflow), %ld wrong "
          "(plain %ld, cached %ld, block engine %ld, JIT %ld); %ld handed to the plain path\n",
          cases, cov, bad, bad_e[0], bad_e[1], bad_e[2], bad_e[3], plainpath);
  return bad != 0;
}

int selftest_main (int argc, char **argv)
{
  emu_log = stderr;
  mem_init ();
  if (argc >= 3 && !strcmp (argv[2], "mult")) return selftest_mult ();
  if (argc >= 3 && !strcmp (argv[2], "cplb")) return selftest_cplb ();
  if (argc >= 3 && !strcmp (argv[2], "slots")) return selftest_slots (argc >= 4 ? atoi (argv[3]) : 64);
  if (argc >= 3 && !strcmp (argv[2], "rnd")) return selftest_rnd ();
  if (argc >= 3 && !strcmp (argv[2], "jitdump")) { extern int bfin_jit_dump (int, char **); emu_log = 0; return bfin_jit_dump (argc - 3, argv + 3); }
  if (argc >= 3 && !strcmp (argv[2], "jit")) { extern int bfin_jit_selftest (int); emu_log = 0; return bfin_jit_selftest (argc >= 4 ? atoi (argv[3]) : 100000); }
  if (argc >= 3 && !strcmp (argv[2], "fast")) { extern int bfin_fast_selftest (int); emu_log = 0; return bfin_fast_selftest (argc >= 4 ? atoi (argv[3]) : 8); }
  if (argc >= 3 && !strcmp (argv[1], "--rom-compare"))
    return rom_compare (argv[2], argc >= 4 ? atoi (argv[3]) : 20000, argc >= 5 ? argv[4] : 0);
  if (argc >= 4 && !strcmp (argv[1], "--rom-call")) {
    /* --rom-call ROM ADDR [R0 [R1 [R2 [R3]]]]: one call of the ROM's code and of rom.c's, from the same registers
       (memory: the test's buffers at 0x8fe00000, R0..R3 may point there) */
    if (rom_map_file (argv[2])) return 2;
    u32 addr = strtoul (argv[3], 0, 16);
    memset (&cs, 0, sizeof cs);
    for (int i = 0; i < 8; i++) cs.r[i] = 0xdead0000 + i;
    for (int i = 0; i < 6; i++) cs.p[i] = 0xbeef0000 + i;
    for (int i = 4; i < argc && i < 8; i++) cs.r[i - 4] = strtoul (argv[i], 0, 16);
    if (getenv ("P0")) cs.p[0] = strtoul (getenv ("P0"), 0, 16);
    if (getenv ("MEM")) { const char *m = getenv ("MEM"); for (int i = 0; m[2 * i] && m[2 * i + 1] && i < 4096; i++) { char b[3] = { m[2 * i], m[2 * i + 1], 0 }; cs.mem[i] = strtoul (b, 0, 16); } }
    struct result h, r;
    run_hle (addr, &h);
    u32 hm[8]; for (int i = 0; i < 8; i++) hm[i] = mem_read32 (T_BUF + 4 * i);
    u32 hr[4]; for (int i = 0; i < 4; i++) hr[i] = DREG (i);
    run_rom (addr, &r);
    printf ("ROM   R0 %08x R1 %08x R2 %08x R3 %08x CC %d PC %08x status %d  mem", DREG (0), DREG (1), DREG (2), DREG (3), CCREG, PCREG, r.status);
    for (int i = 0; i < 8; i++) printf (" %08x", mem_read32 (T_BUF + 4 * i));
    printf ("\nrom.c R0 %08x R1 %08x R2 %08x R3 %08x CC %d PC %08x            mem", hr[0], hr[1], hr[2], hr[3], h.cc, h.pc);
    for (int i = 0; i < 8; i++) printf (" %08x", hm[i]);
    printf ("\n");
    return 0;
  }
  fprintf (stderr, "usage: op1emu --self-test mult | --rom-compare ROM [N [ADDR]] | --rom-call ROM ADDR [R0..R3]\n");
  return 2;
}
