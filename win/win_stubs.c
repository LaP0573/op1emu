/* What src/live.c gave the other files; the Windows build has no live view yet. */
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

int emu_live;

static void not_yet (const char *what)
{
  fprintf (stderr, "%s is not in the Windows build yet\n", what);
  exit (2);
}

void live_init (const char *path, uint64_t fork_ms) { not_yet ("--live"); }

int live_frame_skip;
void live_idle (uint64_t t) { }
void live_poll (void) { }
void live_end (const char *why) { }
void live_log_line (const char *line) { }
