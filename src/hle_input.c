/* open-field emulator: keys and knobs from a script (--input FILE).
 *
 * On the unit the keyboard controller (a PSoC on a UART) sends the state of every key; the firmware's handler of
 * that message (0x8fca5436, a word of the controller's table at 0x8490d6c8) compares it with the last state and,
 * for each key that changed, hands the key thread a record {key, value: 127 down or 0 up, the clock at the change
 * (two words)} through 0x8c0b2794 (post), then wakes the key thread through 0x8c0b2530 (give its semaphore).
 * Knob turns reach the key thread as four counters at 0x8497d808 (one word per knob, blue first): the key thread
 * takes the even part of a counter when it wakes and hands the turn on, 1024 a step (0x8c0b26d8..0x8c0b2720).
 *
 * The emulator does what the handler does, from the main thread between two turns of its loop (0x8c0b2ee6, right
 * before its 8 ms delay): it calls the firmware's own post and give functions there, as a call made by the main
 * thread. A turn adds 2 a step to the knob's counter and gives the semaphore. The UART and the PSoC's own message
 * are not modelled; the keyboard state the firmware keeps (+0x823c of the controller's object) does not change.
 *
 * A step is a detent (checked against the firmware 2026-11-30): the reader of the controller's messages (0x8fc8b5c0)
 * hands a turn's knob (0..3, blue first) and signed counts to the accumulate 0x8c0b294c, which adds them to the
 * knob's word under a lock, and gives; it keeps nothing else for a turn. Two counts are one detent of 1024, and the
 * key thread hands the shown controller the knob's number, plus 4 while shift (38) is down. So a turn sent with shift
 * down is another turn: in TE's sound list shift + blue walks the sounds, not the folders. TE's lists move a row per
 * four detents (their own divisor).
 *
 * The script, one event a line, times in ms of the unit's time since the start:
 *   8000 down 38          a key goes down (key numbers: module/build_r6e_card.h, Op1fInput: 0 help, 1 metronome,
 *   8100 up 38            2..5 synth drum tape mixer, 6..9 the keys under the screen, 38 shift, 54..57 the knobs'
 *   9000 press 1          clicks, 61..64 the knobs pressed); press = down, then up 80 ms later
 *   9500 turn 0 3         knob 0 (blue) .. 3 (red), steps (negative the other way)
 *   9900 shot name        the frame buffer to out/shots/name.raw
 *   9950 jack in          a cable into the line input jack (jack out: taken out); see below
 *   when "TEXT" +MS press 6   an event set off by the firmware's log: MS after the first log line holding TEXT (any
 *                            event of the list but shot and jack; +MS may be left out: at once). Each fires once.
 *   # a comment
 *
 * The line input's jack. The firmware gets "line jack inserted" and "removed" as events of the key thread's loop
 * (0x8c0b3510.., "Event: line jack inserted"): it posts key 58 (0x3a) with the value 1 (in) or 0 (out) to the key
 * thread (records 0x8400dfc8 / 0x8400dfd8), gives its semaphore, and sets the jack's state word 0x8401b040 through
 * 0x8c0e11f8 (1 or 0). A jack event here does the same three calls. Without a cable the input screen skips line in.
 * --line-in (devices.c) puts a cable in at 5 s of the unit's time (--line-in-jack MS; 0 for none). As on the
 * unit, the cable going in switches the input screen's source to line in (0x8d504374 with 1, from 0x8c0d1a70).
 *
 * --kb-handler (and always with the USB MIDI link, src/usbmidi.c): keys 0..63 go in through the keyboard controller's
 * own handler instead, as the controller's report reaches it on the unit: 0x8fca5436 (its object 0x8497d840, a message
 * {0, 0, 0x42, 8, the 64 key bits little endian}) with every key held set. The handler compares the bits with the map
 * it keeps at the object's +0x823c / +0x8240, posts and wakes the key thread for each key that changed, then stores
 * the map (0x8fca54dc, where open-field's base keeps its copy for the door's confirm page: build_door4.s). So code
 * that reads which keys are held (the door's T1 and T2) sees the script's keys. Off by default: the runs stay as
 * they were.
 */
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "emu.h"

#define MAIN_LOOP_PC 0x8c0b2ee6      /* the main thread's loop, right before its 8 ms delay */
#define FW_POST      0x8c0b2794      /* post a key record to the key thread */
#define FW_GIVE      0x8c0b2530      /* wake the key thread */
#define KNOB_COUNTS  0x8497d808
#define RETURN_PC    0x0400fff0      /* a boot ROM address nothing uses: the called function returns here */
#define FW_JACK_SET  0x8c0e11f8      /* the line jack's state (1 in, 0 out) into 0x8401b040 */
#define KEY_LINE_JACK 58             /* the key the line jack's events post: 1 in, 0 out */
#define KB_HANDLER   0x8fca5436      /* the keyboard controller's key map handler (object, message) */
#define KB_OBJECT    0x8497d840      /* its object: the map of the keys held at +0x823c (0..31) and +0x8240 (32..63) */
int emu_kb_handler;                  /* --kb-handler */
static u64 kb_held;

enum { EV_DOWN, EV_UP, EV_TURN, EV_SHOT, EV_JACK };
void hle_input_live_init (void);
struct ev { u64 ms; int kind, a, b; char name[64]; };
static struct ev *evs;
static int nev, next_ev;
/* events set off by a log line (when "TEXT" +MS ...): waiting, then due at a time */
struct trig { char text[160]; u64 delay; struct ev e; int fired; };
static struct trig *trigs;
static int ntrig;
static struct ev tq[64];
static int ntq;

/* a call into the firmware made from a hook: the registers as they were, restored when it returns */
static struct bfin_cpu_state saved;
static int in_call, pending_give, pending_jack;   /* pending_jack: 1 + the state to set after the give */
extern const char *emu_line_in_path;
u64 emu_line_in_jack_ms = 5000;
static int line_in_jack_done;
static u64 calls_made;

static void call_fw2 (u32 pc, u32 fn, u32 r0, u32 r1)
{
  saved = cpu->state;
  u32 sp = (SPREG - 96) & ~3u;
  SPREG = sp;
  DREG (0) = r0;
  DREG (1) = r1;
  RETSREG = RETURN_PC;
  PCREG = fn;
  in_call = 1;
  calls_made++;
}
static void call_fw (u32 pc, u32 fn, u32 r0) { call_fw2 (pc, fn, r0, DREG (1)); }

static int h_return (u32 pc, void *a)
{
  if (!in_call) { emu_stop ("input: a return to %08x with no call made", pc); return 1; }
  /* everything back as it was at the hook, but the clock */
  bu32 c0 = cpu->state.cycles[0], c1 = cpu->state.cycles[1], c2 = cpu->state.cycles[2];
  u32 ksp = cpu->state.ksp, usp = cpu->state.usp, seqstat = cpu->state.seqstat;
  cpu->state = saved;
  cpu->state.cycles[0] = c0; cpu->state.cycles[1] = c1; cpu->state.cycles[2] = c2;
  cpu->state.ksp = ksp; cpu->state.usp = usp; cpu->state.seqstat = seqstat;
  in_call = 0;
  return 1;          /* PC is the hook's again: it looks for more */
}

static void shot (const char *name)
{
  u32 fb = emu_frame_addr ();
  char path[700];
  snprintf (path, sizeof path, "%s/shots", emu_out_dir);
  mkdir (path, 0755);
  snprintf (path, sizeof path, "%s/shots/%s.raw", emu_out_dir, name);
  FILE *f = fopen (path, "wb");
  if (!f) return;
  for (u32 i = 0; i < 480 * 256 * 2; i++) fputc (mem_read8 (fb + i), f);
  fclose (f);
  LOG ("input: %.3f s: the screen to %s\n", (double) emu_time / CCLK_HZ, path);
}

/* live mode (src/live.c): events from the server, taken at the next turn of the main loop, before the script's */
#define LQ 1024
static struct ev lq[LQ];
static int lq_head, lq_tail;
void hle_input_live (int kind, int a, int b)
{
  if (((lq_tail + 1) % LQ) == lq_head) { LOG ("input: live queue full, event dropped\n"); return; }
  lq[lq_tail] = (struct ev) { 0, kind == 0 ? EV_DOWN : kind == 1 ? EV_UP : EV_TURN, a, b, "" };
  lq_tail = (lq_tail + 1) % LQ;
}

/* for live mode's status: the live events not yet handed in, and the last one handed in */
int hle_input_pending (void) { return (lq_tail - lq_head + LQ) % LQ; }
char hle_input_last[64];

static struct ev *next_due (u64 now_ms)
{
  if (lq_head != lq_tail) { struct ev *e = &lq[lq_head]; lq_head = (lq_head + 1) % LQ; return e; }
  if (next_ev < nev && evs[next_ev].ms <= now_ms) return &evs[next_ev++];
  if (ntq && tq[0].ms <= now_ms) {
    static struct ev e;
    e = tq[0];
    memmove (tq, tq + 1, --ntq * sizeof *tq);
    return &e;
  }
  return 0;
}

/* src/hle.c: every line of the firmware's log (only looked at when the script has "when" lines) */
void hle_input_log_line (const char *line)
{
  for (int i = 0; i < ntrig; i++) {
    if (trigs[i].fired || !strstr (line, trigs[i].text)) continue;
    trigs[i].fired = 1;
    struct ev e = trigs[i].e;
    e.ms = emu_time / (CCLK_HZ / 1000) + trigs[i].delay;
    if (ntq == 64) { LOG ("input: too many events set off at once: '%s' dropped\n", trigs[i].text); continue; }
    int k = ntq++;
    while (k > 0 && tq[k - 1].ms > e.ms) { tq[k] = tq[k - 1]; k--; }
    tq[k] = e;
    LOG ("input: %.3f s: the log said \"%s\": an event at %llu ms\n", (double) emu_time / CCLK_HZ, trigs[i].text,
         (unsigned long long) e.ms);
  }
}
int hle_input_triggers (void) { return ntrig; }

static int h_main_loop (u32 pc, void *a)
{
  if (in_call) return 0;
  if (pending_give) {
    pending_give = 0;
    call_fw (pc, FW_GIVE, 0);
    return 1;
  }
  if (pending_jack) {
    int v = pending_jack - 1;
    pending_jack = 0;
    call_fw (pc, FW_JACK_SET, v);
    return 1;
  }
  u64 now_ms = emu_time / (CCLK_HZ / 1000);
  struct ev *e, jack_auto = { 0, EV_JACK, 1, 0, "" };
  if (emu_line_in_path && !line_in_jack_done && emu_line_in_jack_ms && now_ms >= emu_line_in_jack_ms) {
    /* --line-in: a cable into the line jack once the unit is up (--line-in-jack MS, 5000 by default: at the first
       pass of the main loop, 2.5 s, the key went nowhere and the source stayed the mic; 0: no cable) */
    line_in_jack_done = 1;
    e = &jack_auto;
    goto key;
  }
  while ((e = next_due (now_ms))) {
    if (e->kind == EV_SHOT) { shot (e->name); continue; }
    if (e->kind == EV_TURN) {
      u32 addr = KNOB_COUNTS + 4 * (e->a & 3);
      mem_write32 (addr, mem_read32 (addr) + 2 * e->b);
      LOG ("input: %.3f s: knob %d turned %d step(s)\n", (double) emu_time / CCLK_HZ, e->a, e->b);
      snprintf (hle_input_last, sizeof hle_input_last, "turn %d %+d at %llu ms", e->a, e->b,
                (unsigned long long) (emu_time / (CCLK_HZ / 1000)));
      call_fw (pc, FW_GIVE, 0);
      return 1;
    }
  key:
    if (e->kind == EV_JACK) {                                /* the line jack: key 58 with 1 or 0, then its state */
      u32 rec = ((SPREG - 96) & ~3u) + 32;
      mem_write32 (rec, KEY_LINE_JACK);
      mem_write32 (rec + 4, e->a ? 1 : 0);
      mem_write32 (rec + 8, cpu->state.cycles[0]);
      mem_write32 (rec + 12, cpu->state.cycles[1]);
      LOG ("input: %.3f s: a cable %s the line jack\n", (double) emu_time / CCLK_HZ, e->a ? "into" : "out of");
      call_fw (pc, FW_POST, rec);
      pending_give = 1;
      pending_jack = 1 + (e->a ? 1 : 0);
      return 1;
    }
    if (emu_kb_handler && e->a >= 0 && e->a < 64) {
      /* the controller's report of every key held, to its own handler (see the top) */
      u64 bit = 1ull << e->a;
      kb_held = e->kind == EV_DOWN ? kb_held | bit : kb_held & ~bit;
      u32 msg = ((SPREG - 96) & ~3u) + 32;
      u8 m[12] = { 0, 0, 0x42, 8 };
      for (int i = 0; i < 8; i++) m[4 + i] = kb_held >> (8 * i);
      mem_write_buf (msg, m, sizeof m);
      LOG ("input: %.3f s: key %d %s (the controller's report to its handler: %016llx held)\n", (double) emu_time / CCLK_HZ,
           e->a, e->kind == EV_DOWN ? "down" : "up", (unsigned long long) kb_held);
      snprintf (hle_input_last, sizeof hle_input_last, "%s %d at %llu ms", e->kind == EV_DOWN ? "down" : "up", e->a,
                (unsigned long long) (emu_time / (CCLK_HZ / 1000)));
      call_fw2 (pc, KB_HANDLER, KB_OBJECT, msg);
      return 1;
    }
    /* the record, as the handler of the keyboard's message makes it, in the stack below the call's frame */
    u32 rec = ((SPREG - 96) & ~3u) + 32;
    mem_write32 (rec, e->a);
    mem_write32 (rec + 4, e->kind == EV_DOWN ? 127 : 0);
    mem_write32 (rec + 8, cpu->state.cycles[0]);
    mem_write32 (rec + 12, cpu->state.cycles[1]);
    LOG ("input: %.3f s: key %d %s\n", (double) emu_time / CCLK_HZ, e->a, e->kind == EV_DOWN ? "down" : "up");
    snprintf (hle_input_last, sizeof hle_input_last, "%s %d at %llu ms", e->kind == EV_DOWN ? "down" : "up", e->a,
              (unsigned long long) (emu_time / (CCLK_HZ / 1000)));
    call_fw (pc, FW_POST, rec);
    pending_give = 1;
    return 1;
  }
  return 0;
}

void hle_input_load (const char *path)
{
  FILE *f = fopen (path, "r");
  if (!f) { fprintf (stderr, "input: cannot open %s\n", path); exit (2); }
  char line[256];
  int cap = 0;
  while (fgets (line, sizeof line, f)) {
    char *c = strchr (line, '#');
    if (c) *c = 0;
    unsigned long long ms;
    char what[32], arg[64] = "";
    int b = 0, n;
    char *w = line;
    while (*w == ' ' || *w == '\t') w++;
    if (!strncmp (w, "when", 4) && (w[4] == ' ' || w[4] == '\t')) {
      /* when "TEXT" [+MS] EVENT ARGS: the event's line without its time */
      char *q1 = strchr (w, '"'), *q2 = q1 ? strchr (q1 + 1, '"') : 0;
      if (!q2) { fprintf (stderr, "input: a when line needs \"TEXT\": %s\n", line); exit (2); }
      trigs = realloc (trigs, (ntrig + 1) * sizeof *trigs);
      struct trig *t = &trigs[ntrig];
      memset (t, 0, sizeof *t);
      snprintf (t->text, sizeof t->text, "%.*s", (int) (q2 - q1 - 1), q1 + 1);
      char *r = q2 + 1;
      while (*r == ' ' || *r == '\t') r++;
      if (*r == '+') { t->delay = strtoull (r + 1, &r, 10); }
      n = sscanf (r, "%31s %63s %d", what, arg, &b);
      t->e = (struct ev) { 0, 0, atoi (arg), b, "" };
      if (n < 1) { fprintf (stderr, "input: a when line without its event: %s\n", line); exit (2); }
      if (!strcmp (what, "down")) t->e.kind = EV_DOWN;
      else if (!strcmp (what, "up")) t->e.kind = EV_UP;
      else if (!strcmp (what, "turn")) t->e.kind = EV_TURN;
      else if (!strcmp (what, "press")) {          /* down now, up 80 ms later: two triggers on one text */
        t->e.kind = EV_DOWN;
        ntrig++;
        trigs = realloc (trigs, (ntrig + 1) * sizeof *trigs);
        trigs[ntrig] = trigs[ntrig - 1];
        trigs[ntrig].e.kind = EV_UP;
        trigs[ntrig].delay += 80;
      }
      else { fprintf (stderr, "input: a when line takes down, up, press or turn: %s\n", line); exit (2); }
      ntrig++;
      continue;
    }
    n = sscanf (line, "%llu %31s %63s %d", &ms, what, arg, &b);
    if (n < 2) continue;
    if (nev + 2 > cap) { cap = cap ? cap * 2 : 64; evs = realloc (evs, cap * sizeof *evs); }
    struct ev e = { ms, 0, atoi (arg), b, "" };
    if (!strcmp (what, "down")) e.kind = EV_DOWN;
    else if (!strcmp (what, "up")) e.kind = EV_UP;
    else if (!strcmp (what, "turn")) e.kind = EV_TURN;
    else if (!strcmp (what, "shot")) { e.kind = EV_SHOT; snprintf (e.name, sizeof e.name, "%s", arg); }
    else if (!strcmp (what, "jack")) { e.kind = EV_JACK; e.a = !strcmp (arg, "in"); }
    else if (!strcmp (what, "press")) {
      e.kind = EV_DOWN; evs[nev++] = e;
      e.kind = EV_UP; e.ms = ms + 80;
    }
    else { fprintf (stderr, "input: what is '%s'? (%s)\n", what, line); exit (2); }
    evs[nev++] = e;
  }
  fclose (f);
  /* a stable sort: events of one time keep the script's order */
  for (int i = 1; i < nev; i++)
    for (int j = i; j > 0 && evs[j - 1].ms > evs[j].ms; j--) { struct ev t = evs[j]; evs[j] = evs[j - 1]; evs[j - 1] = t; }
  hle_input_live_init ();
  if (ntrig) fprintf (stderr, "input: %d event(s) and %d set off by the log from %s\n", nev, ntrig, path);
  else fprintf (stderr, "input: %d event(s) from %s\n", nev, path);
}

void hle_input_live_init (void)
{
  static int hooked;
  if (hooked++) return;
  hook_add (MAIN_LOOP_PC, h_main_loop, 0, "input: the main loop");
  hook_add (RETURN_PC, h_return, 0, "input: return");
}

void hle_input_report (void)
{
  if (nev) LOG ("input: %d of %d event(s) done, %llu call(s) into the firmware\n", next_ev, nev, (unsigned long long) calls_made);
}
