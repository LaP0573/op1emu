/* The block engine without a JIT (hosts other than Apple silicon): the same names, never on. */
int emu_jit = 0;

static void jit_flush (void) { }
static int jit_on (void) { return 0; }
static void jit_count_block (struct fins *f) { }

void bfin_jit_stats (void) { }

int bfin_jit_dump (int argc, char **argv)
{
  fprintf (stderr, "no JIT on this host\n");
  return 2;
}

int bfin_jit_selftest (int ncases)
{
  fprintf (stderr, "no JIT on this host\n");
  return 2;
}
