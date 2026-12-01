/* open-field emulator: the bus that bfin-sim.c reads and writes through. */
#ifndef OF_EMU_BUS_H
#define OF_EMU_BUS_H
#include <stdint.h>
extern uint8_t **emu_page;            /* 4 KiB pages of RAM, NULL where a page is not RAM (the host's side: no CPLB) */
/* the core's own reads, writes and fetches go through these: the same pages where the CPLBs of the core's present
   mode let the access through at once, NULL where it must be checked (or is not RAM); with the CPLBs off they are
   emu_page itself (src/emu.c, "CPLBs") */
extern uint8_t **emu_page_r, **emu_page_w, **emu_page_x;
uint32_t mmr_read (uint32_t addr, int size);
void mmr_write (uint32_t addr, int size, uint32_t value);
uint32_t bus_read_split (uint32_t a, int size);
void bus_write_split (uint32_t a, int size, uint32_t v);
/* the watchdog job's copy: L1 code is not readable as data on the chip unless bit 16 of the data memory control is set */
void emu_l1code_data_read (uint32_t a);
static inline uint32_t bus_read32 (uint32_t a)
{ if (__builtin_expect ((a >> 16) == 0x11a0, 0)) emu_l1code_data_read (a); uint8_t *p = emu_page_r[a >> 12]; if (__builtin_expect (p != 0, 1) && (a & 0xfff) <= 0xffc) return *(uint32_t *)(p + (a & 0xfff)); return bus_read_split (a, 4); }
static inline uint16_t bus_read16 (uint32_t a)
{ if (__builtin_expect ((a >> 16) == 0x11a0, 0)) emu_l1code_data_read (a); uint8_t *p = emu_page_r[a >> 12]; if (__builtin_expect (p != 0, 1) && (a & 0xfff) <= 0xffe) return *(uint16_t *)(p + (a & 0xfff)); return bus_read_split (a, 2); }
static inline uint8_t bus_read8 (uint32_t a)
{ if (__builtin_expect ((a >> 16) == 0x11a0, 0)) emu_l1code_data_read (a); uint8_t *p = emu_page_r[a >> 12]; if (__builtin_expect (p != 0, 1)) return p[a & 0xfff]; return bus_read_split (a, 1); }
extern uint32_t emu_watch_lo, emu_watch_hi;  /* one range of writes to report */
/* pages that hold instructions in the decoded-instruction cache (core/bfin-sim.c): a write there makes their entries
   stale (their page's count goes up) */
extern unsigned char *emu_code_page;
extern uint32_t *emu_code_gen;
extern int pa_hazards; void pa_code_write (uint32_t a);
static inline void emu_code_write (uint32_t a) { if (__builtin_expect (emu_code_page[a >> 12], 0)) { emu_code_gen[a >> 12]++; if (__builtin_expect (pa_hazards, 0)) pa_code_write (a); } }
void emu_watch_hit (uint32_t a, int size, uint32_t v);
static inline void bus_write32 (uint32_t a, uint32_t v)
{ uint8_t *p = emu_page_w[a >> 12]; emu_code_write (a); if (__builtin_expect (a - emu_watch_lo < emu_watch_hi - emu_watch_lo, 0)) emu_watch_hit (a, 4, v);
  if (__builtin_expect (p != 0, 1) && (a & 0xfff) <= 0xffc) { *(uint32_t *)(p + (a & 0xfff)) = v; return; } bus_write_split (a, 4, v); }
static inline void bus_write16 (uint32_t a, uint16_t v)
{ uint8_t *p = emu_page_w[a >> 12]; emu_code_write (a); if (__builtin_expect (a - emu_watch_lo < emu_watch_hi - emu_watch_lo, 0)) emu_watch_hit (a, 2, v);
  if (__builtin_expect (p != 0, 1) && (a & 0xfff) <= 0xffe) { *(uint16_t *)(p + (a & 0xfff)) = v; return; } bus_write_split (a, 2, v); }
static inline void bus_write8 (uint32_t a, uint8_t v)
{ uint8_t *p = emu_page_w[a >> 12]; emu_code_write (a); if (__builtin_expect (a - emu_watch_lo < emu_watch_hi - emu_watch_lo, 0)) emu_watch_hit (a, 1, v);
  if (__builtin_expect (p != 0, 1)) { p[a & 0xfff] = v; return; } bus_write_split (a, 1, v); }
uint16_t emu_ifetch_fault (uint32_t a);
static inline uint16_t bus_ifetch16 (uint32_t a)
{ uint8_t *p = emu_page_x[a >> 12]; if (__builtin_expect (p != 0, 1)) return *(uint16_t *)(p + (a & 0xfff)); return emu_ifetch_fault (a); }
#endif
