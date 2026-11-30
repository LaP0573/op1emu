/* open-field emulator of the OP-1 Field (ADSP-BF707, Blackfin+): shared declarations. */
#ifndef OF_EMU_H
#define OF_EMU_H
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <setjmp.h>
#include "sim-main.h"
#include "bfin-sim.h"
#include "dv-bfin_cec.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

extern SIM_CPU *cpu;
extern u64 emu_time;            /* core cycles since the start (CCLK, 400 MHz) */
extern u64 emu_insns;           /* instructions executed */
extern FILE *emu_log;           /* the emulator's own log: models, first MMR accesses, hooks */
extern int emu_verbose;
extern char emu_out_dir[512];
#define CCLK_HZ 400000000ull
#define SCLK_HZ 100000000ull

/* memory */
void mem_init (void);
void mem_map (u32 base, u32 size);
u8 *mem_ptr (u32 addr);          /* host pointer of RAM at addr, NULL when not RAM */
u32 mem_read32 (u32 a);
u16 mem_read16 (u32 a);
u8 mem_read8 (u32 a);
void mem_write32 (u32 a, u32 v);
void mem_write16 (u32 a, u16 v);
void mem_write8 (u32 a, u8 v);
int mem_read_str (u32 a, char *buf, int max);
void mem_read_buf (u32 a, void *buf, u32 n);
void mem_write_buf (u32 a, const void *buf, u32 n);
void emu_code_write_range (u32 a, u32 n);   /* host-side writes into emulated memory: cached code there is stale */

/* the core event controller */
struct cec_state {
  u32 evt[16];
  u32 evt_override, imask, ipend, ilat, iprio;
  u32 sid;                       /* Blackfin+ CEC_SID: the system interrupt being served */
};
extern struct cec_state cec;
extern volatile int cec_pending;  /* check for a latched interrupt after this instruction */
void cec_check (void);
u32 cec_mmr_read (u32 addr);
void cec_mmr_write (u32 addr, u32 v);

/* events: a device asks to be called at a time */
typedef void (*event_fn) (void *arg);
int event_at (u64 when, event_fn fn, void *arg);     /* returns an id */
void event_cancel (int id);
extern u64 event_next;

/* system event controller (SEC) */
void sec_raise (int sid);
void sec_init (void);
u32 sec_read (u32 addr, int size, int *handled);
void sec_write (u32 addr, int size, u32 v, int *handled);

/* MMRs */
void mmr_init (void);
u32 mmr_store_get (u32 addr);
void mmr_store_set (u32 addr, u32 v);

/* hooks at a PC: return 1 when the hook did the function (PC set by the hook), 0 to run the instruction */
typedef int (*hook_fn) (u32 pc, void *arg);
void hook_add (u32 pc, hook_fn fn, void *arg, const char *name);
extern u8 *hook_page;            /* 1 where a 4 KiB page holds a hook */
int hook_run (u32 pc);
void hle_init (void);
void hle_return (u32 value);    /* return from the hooked function with R0 = value */
u32 hle_arg (int n);            /* the n-th argument (0-based) of the function being entered */

/* the screen: the frame last handed to the display (0x8401afb4, set by 0x8c0e0bf4), else the one being drawn
   (0x0801b804). The two frames are 0x8c000000 and 0x88000000, 480 columns of 256 RGB565 pixels, 216 shown */
static inline u32 emu_frame_addr (void)
{
  u32 f = mem_read32 (0x8401afb4);
  return f && mem_ptr (f) ? f : mem_read32 (0x0801b804);
}

/* the stop */
void emu_stop (const char *why, ...);
void emu_dump_state (FILE *f);
const char *emu_sym (u32 pc);

#define LOG(...) do { if (emu_log) { fprintf (emu_log, __VA_ARGS__); } } while (0)
#endif
