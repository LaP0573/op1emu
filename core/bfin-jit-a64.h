/* emulator-jit: a small ARM64 (A64) instruction emitter for the JIT (core/bfin-jit.c).

   The encodings are the Arm Architecture Reference Manual's (Arm DDI 0487, "A64 Instruction Set Encoding"),
   written out by hand: only the forms the JIT uses. Registers are numbers 0..31; 31 is the zero register (WZR/XZR)
   in data-processing forms and SP in address and immediate-add forms, as the manual says for each. Every function
   appends one 32-bit word at j->p. */
#ifndef OF_BFIN_JIT_A64_H
#define OF_BFIN_JIT_A64_H
#include <stdint.h>

typedef struct a64buf { uint32_t *p, *start, *end; int overflow; } a64buf;

static inline void a64_w (a64buf *b, uint32_t insn)
{
  if (b->p < b->end) *b->p++ = insn;
  else b->overflow = 1;
}

enum { A64_EQ = 0, A64_NE, A64_HS, A64_LO, A64_MI, A64_PL, A64_VS, A64_VC, A64_HI, A64_LS, A64_GE, A64_LT, A64_GT,
       A64_LE, A64_AL };
#define A64_ZR 31
#define A64_SP 31

/* data processing, registers; sf: 1 for 64-bit */
static inline void a64_addr (a64buf *b, int sf, int rd, int rn, int rm, int lsl)   /* ADD rd, rn, rm, LSL #lsl */
{ a64_w (b, (sf ? 0x8B000000u : 0x0B000000u) | (rm << 16) | ((lsl & 63) << 10) | (rn << 5) | rd); }
static inline void a64_addsr (a64buf *b, int sf, int rd, int rn, int rm)           /* ADDS */
{ a64_w (b, (sf ? 0xAB000000u : 0x2B000000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_subr (a64buf *b, int sf, int rd, int rn, int rm, int lsl)   /* SUB rd, rn, rm, LSL #lsl */
{ a64_w (b, (sf ? 0xCB000000u : 0x4B000000u) | (rm << 16) | ((lsl & 63) << 10) | (rn << 5) | rd); }
static inline void a64_subsr (a64buf *b, int sf, int rd, int rn, int rm)           /* SUBS; CMP is rd = ZR */
{ a64_w (b, (sf ? 0xEB000000u : 0x6B000000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_addr_lsr (a64buf *b, int sf, int rd, int rn, int rm, int sh) /* ADD rd, rn, rm, LSR #sh */
{ a64_w (b, (sf ? 0x8B400000u : 0x0B400000u) | (rm << 16) | ((sh & 63) << 10) | (rn << 5) | rd); }
static inline void a64_orrr_lsl (a64buf *b, int sf, int rd, int rn, int rm, int lsl) /* ORR rd, rn, rm, LSL #lsl */
{ a64_w (b, (sf ? 0xAA000000u : 0x2A000000u) | (rm << 16) | ((lsl & 63) << 10) | (rn << 5) | rd); }
static inline void a64_andr (a64buf *b, int sf, int rd, int rn, int rm)
{ a64_w (b, (sf ? 0x8A000000u : 0x0A000000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_andsr (a64buf *b, int sf, int rd, int rn, int rm)           /* ANDS; TST is rd = ZR */
{ a64_w (b, (sf ? 0xEA000000u : 0x6A000000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_orrr (a64buf *b, int sf, int rd, int rn, int rm)
{ a64_w (b, (sf ? 0xAA000000u : 0x2A000000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_eorr (a64buf *b, int sf, int rd, int rn, int rm)
{ a64_w (b, (sf ? 0xCA000000u : 0x4A000000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_bicr (a64buf *b, int sf, int rd, int rn, int rm)           /* rn & ~rm */
{ a64_w (b, (sf ? 0x8A200000u : 0x0A200000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_ornr (a64buf *b, int sf, int rd, int rn, int rm)           /* rn | ~rm; MVN is rn = ZR */
{ a64_w (b, (sf ? 0xAA200000u : 0x2A200000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_mov (a64buf *b, int sf, int rd, int rm)                    /* ORR rd, ZR, rm */
{ if (rd != rm || !sf) a64_orrr (b, sf, rd, A64_ZR, rm); }
static inline void a64_lslv (a64buf *b, int sf, int rd, int rn, int rm)
{ a64_w (b, (sf ? 0x9AC02000u : 0x1AC02000u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_lsrv (a64buf *b, int sf, int rd, int rn, int rm)
{ a64_w (b, (sf ? 0x9AC02400u : 0x1AC02400u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_asrv (a64buf *b, int sf, int rd, int rn, int rm)
{ a64_w (b, (sf ? 0x9AC02800u : 0x1AC02800u) | (rm << 16) | (rn << 5) | rd); }
static inline void a64_madd (a64buf *b, int sf, int rd, int rn, int rm, int ra)    /* rd = ra + rn * rm */
{ a64_w (b, (sf ? 0x9B000000u : 0x1B000000u) | (rm << 16) | (ra << 10) | (rn << 5) | rd); }
static inline void a64_mul (a64buf *b, int sf, int rd, int rn, int rm) { a64_madd (b, sf, rd, rn, rm, A64_ZR); }
static inline void a64_smull (a64buf *b, int rd, int rn, int rm)                  /* Xd = Wn * Wm, signed */
{ a64_w (b, 0x9B200000u | (rm << 16) | (A64_ZR << 10) | (rn << 5) | rd); }
static inline void a64_umull (a64buf *b, int rd, int rn, int rm)                  /* Xd = Wn * Wm, unsigned */
{ a64_w (b, 0x9BA00000u | (rm << 16) | (A64_ZR << 10) | (rn << 5) | rd); }
static inline void a64_csel (a64buf *b, int sf, int rd, int rn, int rm, int cond) /* rd = cond ? rn : rm */
{ a64_w (b, (sf ? 0x9A800000u : 0x1A800000u) | (rm << 16) | (cond << 12) | (rn << 5) | rd); }
static inline void a64_csinc (a64buf *b, int sf, int rd, int rn, int rm, int cond) /* rd = cond ? rn : rm + 1 */
{ a64_w (b, (sf ? 0x9A800400u : 0x1A800400u) | (rm << 16) | (cond << 12) | (rn << 5) | rd); }
static inline void a64_cset (a64buf *b, int rd, int cond)                          /* Wd = cond ? 1 : 0 */
{ a64_csinc (b, 0, rd, A64_ZR, A64_ZR, cond ^ 1); }
static inline void a64_clz (a64buf *b, int sf, int rd, int rn)
{ a64_w (b, (sf ? 0xDAC01000u : 0x5AC01000u) | (rn << 5) | rd); }

/* bitfield moves */
static inline void a64_ubfm (a64buf *b, int sf, int rd, int rn, int immr, int imms)
{ a64_w (b, (sf ? 0xD3400000u : 0x53000000u) | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
static inline void a64_sbfm (a64buf *b, int sf, int rd, int rn, int immr, int imms)
{ a64_w (b, (sf ? 0x93400000u : 0x13000000u) | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
static inline void a64_bfm (a64buf *b, int sf, int rd, int rn, int immr, int imms)
{ a64_w (b, (sf ? 0xB3400000u : 0x33000000u) | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
static inline void a64_lsli (a64buf *b, int sf, int rd, int rn, int s)
{ int w = sf ? 64 : 32; a64_ubfm (b, sf, rd, rn, (w - s) & (w - 1), w - 1 - s); }
static inline void a64_lsri (a64buf *b, int sf, int rd, int rn, int s) { a64_ubfm (b, sf, rd, rn, s, sf ? 63 : 31); }
static inline void a64_asri (a64buf *b, int sf, int rd, int rn, int s) { a64_sbfm (b, sf, rd, rn, s, sf ? 63 : 31); }
static inline void a64_uxtb (a64buf *b, int rd, int rn) { a64_ubfm (b, 0, rd, rn, 0, 7); }
static inline void a64_uxth (a64buf *b, int rd, int rn) { a64_ubfm (b, 0, rd, rn, 0, 15); }
static inline void a64_sxtb (a64buf *b, int rd, int rn) { a64_sbfm (b, 0, rd, rn, 0, 7); }
static inline void a64_sxth (a64buf *b, int rd, int rn) { a64_sbfm (b, 0, rd, rn, 0, 15); }
static inline void a64_sxtw (a64buf *b, int rd, int rn) { a64_sbfm (b, 1, rd, rn, 0, 31); }
/* BFI rd, rn, #lsb, #width: rd's bits lsb..lsb+width-1 from rn's low bits */
static inline void a64_bfi (a64buf *b, int sf, int rd, int rn, int lsb, int width)
{ int w = sf ? 64 : 32; a64_bfm (b, sf, rd, rn, (w - lsb) & (w - 1), width - 1); }
/* UBFX rd, rn, #lsb, #width */
static inline void a64_ubfx (a64buf *b, int sf, int rd, int rn, int lsb, int width)
{ a64_ubfm (b, sf, rd, rn, lsb, lsb + width - 1); }

/* immediates: add/sub with a 12-bit unsigned immediate, optionally shifted by 12 */
static inline void a64_addi (a64buf *b, int sf, int rd, int rn, uint32_t imm12, int sh12)
{ a64_w (b, (sf ? 0x91000000u : 0x11000000u) | (sh12 << 22) | ((imm12 & 0xfff) << 10) | (rn << 5) | rd); }
static inline void a64_subi (a64buf *b, int sf, int rd, int rn, uint32_t imm12, int sh12)
{ a64_w (b, (sf ? 0xD1000000u : 0x51000000u) | (sh12 << 22) | ((imm12 & 0xfff) << 10) | (rn << 5) | rd); }
static inline void a64_addsi (a64buf *b, int sf, int rd, int rn, uint32_t imm12)
{ a64_w (b, (sf ? 0xB1000000u : 0x31000000u) | ((imm12 & 0xfff) << 10) | (rn << 5) | rd); }
static inline void a64_subsi (a64buf *b, int sf, int rd, int rn, uint32_t imm12)   /* CMP is rd = ZR */
{ a64_w (b, (sf ? 0xF1000000u : 0x71000000u) | ((imm12 & 0xfff) << 10) | (rn << 5) | rd); }
static inline void a64_movz (a64buf *b, int sf, int rd, uint32_t imm16, int hw)
{ a64_w (b, (sf ? 0xD2800000u : 0x52800000u) | (hw << 21) | ((imm16 & 0xffff) << 5) | rd); }
static inline void a64_movk (a64buf *b, int sf, int rd, uint32_t imm16, int hw)
{ a64_w (b, (sf ? 0xF2800000u : 0x72800000u) | (hw << 21) | ((imm16 & 0xffff) << 5) | rd); }
static inline void a64_movn (a64buf *b, int sf, int rd, uint32_t imm16, int hw)
{ a64_w (b, (sf ? 0x92800000u : 0x12800000u) | (hw << 21) | ((imm16 & 0xffff) << 5) | rd); }

/* a 32-bit constant into Wd (1 or 2 instructions) */
static inline void a64_movw (a64buf *b, int rd, uint32_t v)
{
  if ((v & 0xffff0000u) == 0) a64_movz (b, 0, rd, v, 0);
  else if ((v & 0xffff) == 0) a64_movz (b, 0, rd, v >> 16, 1);
  else if ((v | 0xffff) == 0xffffffffu) a64_movn (b, 0, rd, ~v & 0xffff, 0);
  else if ((v | 0xffff0000u) == 0xffffffffu) a64_movn (b, 0, rd, (~v >> 16) & 0xffff, 1);
  else { a64_movz (b, 0, rd, v & 0xffff, 0); a64_movk (b, 0, rd, v >> 16, 1); }
}
/* a 64-bit constant into Xd (1 to 4 instructions) */
static inline void a64_movx (a64buf *b, int rd, uint64_t v)
{
  int first = 1;
  for (int hw = 0; hw < 4; hw++)
    {
      uint32_t h = (v >> (16 * hw)) & 0xffff;
      if (!h) continue;
      if (first) a64_movz (b, 1, rd, h, hw), first = 0;
      else a64_movk (b, 1, rd, h, hw);
    }
  if (first) a64_movz (b, 1, rd, 0, 0);
}

/* logical immediates: the manual's DecodeBitMasks, and an encoder checked against it (0 when v has no encoding) */
static inline uint64_t a64_decode_bitmask (int sf, int N, int immr, int imms)
{
  int len = 31 - __builtin_clz ((N << 6) | (~imms & 0x3f));
  if (len < 1) return 0;
  int esize = 1 << len, levels = esize - 1;
  int S = imms & levels, R = immr & levels;
  if (S == levels) return 0;
  uint64_t welem = (S + 1 == 64) ? ~0ull : ((1ull << (S + 1)) - 1);
  uint64_t elem = R ? (((welem >> R) | (welem << (esize - R))) & (esize == 64 ? ~0ull : ((1ull << esize) - 1))) : welem;
  uint64_t r = 0;
  for (int i = 0; i < 64; i += esize) r |= elem << i;
  return sf ? r : (r & 0xffffffffull);
}
static inline int a64_encode_bitmask (int sf, uint64_t v, uint32_t *enc)
{
  int width = sf ? 64 : 32;
  if (!sf) v &= 0xffffffffull;
  for (int N = 0; N <= (sf ? 1 : 0); N++)
    for (int immr = 0; immr < width; immr++)
      for (int imms = 0; imms < 64; imms++)
	{
	  if (!N && (imms & 0x20) && !sf) continue;
	  uint64_t d = a64_decode_bitmask (sf, N, immr, imms);
	  if (d && d == v)
	    {
	      *enc = (N << 22) | (immr << 16) | (imms << 10);
	      return 1;
	    }
	}
  return 0;
}
/* op: 0 AND, 1 ORR, 2 EOR, 3 ANDS; returns 0 when the constant cannot be encoded */
static inline int a64_logi (a64buf *b, int op, int sf, int rd, int rn, uint64_t v)
{
  uint32_t enc;
  if (!a64_encode_bitmask (sf, v, &enc)) return 0;
  static const uint32_t base[2][4] = { { 0x12000000u, 0x32000000u, 0x52000000u, 0x72000000u },
				       { 0x92000000u, 0xB2000000u, 0xD2000000u, 0xF2000000u } };
  a64_w (b, base[sf][op] | enc | (rn << 5) | rd);
  return 1;
}

/* loads and stores, unsigned scaled offset (off must be a multiple of the size and < 4096 * size) */
enum { A64_LDRW, A64_STRW, A64_LDRX, A64_STRX, A64_LDRB, A64_STRB, A64_LDRH, A64_STRH, A64_LDRSBW, A64_LDRSHW };
static const uint32_t a64_ls_base[] = { 0xB9400000u, 0xB9000000u, 0xF9400000u, 0xF9000000u, 0x39400000u, 0x39000000u,
					0x79400000u, 0x79000000u, 0x39C00000u, 0x79C00000u };
static const int a64_ls_size[] = { 4, 4, 8, 8, 1, 1, 2, 2, 1, 2 };
static inline void a64_ldst (a64buf *b, int op, int rt, int rn, uint32_t off)
{
  if (off % a64_ls_size[op] || off / a64_ls_size[op] > 4095) { b->overflow = 1; return; }   /* (not encodable: the region fails) */
  a64_w (b, a64_ls_base[op] | ((off / a64_ls_size[op]) << 10) | (rn << 5) | rt);
}
/* register offset: [Xn, Xm] (option LSL, no shift) */
static const uint32_t a64_lsr_base[] = { 0xB8606800u, 0xB8206800u, 0xF8606800u, 0xF8206800u, 0x38606800u, 0x38206800u,
					 0x78606800u, 0x78206800u, 0x38E06800u, 0x78E06800u };
static inline void a64_ldstr (a64buf *b, int op, int rt, int rn, int rm)
{ a64_w (b, a64_lsr_base[op] | (rm << 16) | (rn << 5) | rt); }
/* [Xn, Xm, LSL #size] (the index scaled by the access's size) */
static inline void a64_ldstrs (a64buf *b, int op, int rt, int rn, int rm)
{ a64_w (b, a64_lsr_base[op] | (1 << 12) | (rm << 16) | (rn << 5) | rt); }
/* pairs of X registers, signed offset / pre-index / post-index (off a multiple of 8, -512..504) */
static inline void a64_stpx (a64buf *b, int rt, int rt2, int rn, int off)
{ a64_w (b, 0xA9000000u | (((off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_ldpx (a64buf *b, int rt, int rt2, int rn, int off)
{ a64_w (b, 0xA9400000u | (((off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_stpx_pre (a64buf *b, int rt, int rt2, int rn, int off)
{ a64_w (b, 0xA9800000u | (((off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_ldpx_post (a64buf *b, int rt, int rt2, int rn, int off)
{ a64_w (b, 0xA8C00000u | (((off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
/* pairs of W registers, signed offset (off a multiple of 4, -256..252) */
static inline void a64_ldpw (a64buf *b, int rt, int rt2, int rn, int off)
{
  if (off % 4 || off > 252 || off < -256) { b->overflow = 1; return; }
  a64_w (b, 0x29400000u | (((off / 4) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt);
}
static inline void a64_stpw (a64buf *b, int rt, int rt2, int rn, int off)
{ a64_w (b, 0x29000000u | (((off / 4) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }

/* SIMD&FP loads and stores (Q 16 bytes, D 8, S 4), unsigned scaled offset; pairs of Q, signed offset */
static inline void a64_ldrq (a64buf *b, int rt, int rn, uint32_t off) { a64_w (b, 0x3DC00000u | ((off / 16) << 10) | (rn << 5) | rt); }
static inline void a64_strq (a64buf *b, int rt, int rn, uint32_t off) { a64_w (b, 0x3D800000u | ((off / 16) << 10) | (rn << 5) | rt); }
static inline void a64_ldrd (a64buf *b, int rt, int rn, uint32_t off) { a64_w (b, 0xFD400000u | ((off / 8) << 10) | (rn << 5) | rt); }
static inline void a64_strd (a64buf *b, int rt, int rn, uint32_t off) { a64_w (b, 0xFD000000u | ((off / 8) << 10) | (rn << 5) | rt); }
static inline void a64_ldrs (a64buf *b, int rt, int rn, uint32_t off) { a64_w (b, 0xBD400000u | ((off / 4) << 10) | (rn << 5) | rt); }
static inline void a64_strs (a64buf *b, int rt, int rn, uint32_t off) { a64_w (b, 0xBD000000u | ((off / 4) << 10) | (rn << 5) | rt); }
static inline void a64_ldpq (a64buf *b, int rt, int rt2, int rn, int off)
{ a64_w (b, 0xAD400000u | (((off / 16) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_stpq (a64buf *b, int rt, int rt2, int rn, int off)
{ a64_w (b, 0xAD000000u | (((off / 16) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
/* ADR Xd, pc + off (bytes, -1 MiB .. 1 MiB); LDR Xt, pc + off (a literal; off a multiple of 4) */
static inline uint32_t a64_adr_enc (int rd, int32_t off) { return 0x10000000u | ((off & 3) << 29) | (((off >> 2) & 0x7ffff) << 5) | rd; }
static inline uint32_t a64_ldrlit_enc (int rt, int32_t off) { return 0x58000000u | (((off >> 2) & 0x7ffff) << 5) | rt; }

/* branches; offsets in instructions (words) from the branch itself */
static inline uint32_t a64_b_enc (int32_t off) { return 0x14000000u | (off & 0x3ffffff); }
static inline uint32_t a64_bl_enc (int32_t off) { return 0x94000000u | (off & 0x3ffffff); }
static inline uint32_t a64_bcond_enc (int cond, int32_t off) { return 0x54000000u | ((off & 0x7ffff) << 5) | cond; }
static inline uint32_t a64_cbz_enc (int sf, int nz, int rt, int32_t off)
{ return (sf ? 0xB4000000u : 0x34000000u) | (nz << 24) | ((off & 0x7ffff) << 5) | rt; }
static inline uint32_t a64_tbz_enc (int nz, int rt, int bit, int32_t off)
{ return 0x36000000u | (nz << 24) | ((bit >> 5) << 31) | ((bit & 31) << 19) | ((off & 0x3fff) << 5) | rt; }
static inline void a64_br (a64buf *b, int rn) { a64_w (b, 0xD61F0000u | (rn << 5)); }
static inline void a64_blr (a64buf *b, int rn) { a64_w (b, 0xD63F0000u | (rn << 5)); }
static inline void a64_ret (a64buf *b) { a64_w (b, 0xD65F03C0u); }
static inline void a64_brk (a64buf *b, int imm) { a64_w (b, 0xD4200000u | ((imm & 0xffff) << 5)); }
#endif
