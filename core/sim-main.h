/* open-field emulator: a stand-in for GDB's sim framework, just enough for bfin-sim.c.
   bfin-sim.c (the Blackfin instruction semantics, GPL-3, from GDB 14.2) is compiled against it. */
#ifndef OF_SIM_MAIN_H
#define OF_SIM_MAIN_H
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
typedef struct sim_cpu SIM_CPU;
typedef struct sim_state *SIM_DESC;
typedef uint32_t address_word;
#define CPU_STATE(cpu) ((SIM_DESC)0)
#define NULL_CIA 0
#define TRACE_INSN(cpu, ...) do { } while (0)
#define TRACE_EXTRACT(cpu, ...) do { } while (0)
#define TRACE_DECODE(cpu, ...) do { } while (0)
#define TRACE_REGISTER(cpu, ...) do { } while (0)
#define TRACE_EVENTS(cpu, ...) do { } while (0)
#define TRACE_BRANCH(cpu, ...) do { } while (0)
#define TRACE_LINENUM_P(cpu) 0
#define TRACE_ANY_P(cpu) 0
#define PROFILE_COUNT_INSN(cpu, pc, insn) do { } while (0)
#define PROFILE_BRANCH_TAKEN(cpu) do { } while (0)
#define PROFILE_BRANCH_UNTAKEN(cpu) do { } while (0)
#define trace_prefix(...) do { } while (0)
#define sim_io_printf(sd, ...) printf (__VA_ARGS__)
#define sim_io_eprintf(sd, ...) fprintf (stderr, __VA_ARGS__)
#define sim_io_flush_stdout(sd) fflush (stdout)
uint64_t emu_cycles (void);
#define sim_events_time(sd) emu_cycles ()
#define ARRAY_SIZE(a) (sizeof (a) / sizeof ((a)[0]))
void emu_idle (SIM_CPU *cpu);
#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef max
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif
#endif
