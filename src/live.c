/* open-field emulator: live mode (--live SOCKET), for a view that shows the screen and takes keys as it runs.
 *
 * The emulator listens on a Unix socket. Its first connection (the server's) is the boot: frames and the firmware's
 * log lines go out while the image boots, input is not taken yet. When the unit's clock reaches --live-fork-ms
 * (6000 by default: the tape screen is up, every pack has started) the emulator forks:
 *   - the child is the first session: it keeps the boot's connection and runs on, paced to the wall clock;
 *   - the parent stays frozen at that moment (the "zygote"): every later connection to the socket gets a new child
 *     forked from it, so a session starts from the booted unit at once (a restart takes no boot).
 * A session works on its own copy of the disk (an APFS clone of the zygote's, out/live/s-PID/disk) and its own logs.
 *
 * Messages to the server: a type byte, a 32-bit little-endian length, the payload.
 *   'F'  a frame: the unit's time in ms (u32), then 480 x 216 RGB565 pixels, row-major, little endian. Sent only
 *        when the frame handed to the display changed, at most every 1/120 s of the unit's time.
 *   'S'  a status line (JSON): state, the unit's time, speed (the unit's seconds a host second), instructions/s.
 *   'L'  a line of the firmware's log, as out/boot.log has it.
 * Lines from the server: "down N", "up N" (a key: the firmware's number), "turn K S" (knob K 0..3 blue..orange,
 * S steps), "quit". Keys and turns go in at the next turn of the main thread's loop (every 8 ms of the unit's time),
 * by the same path as --input (src/hle_input.c).
 *
 * The pacing: a session's unit time never runs ahead of the wall clock (the emulator sleeps in its IDLE skips and
 * between instruction slices); when the host cannot keep up the unit runs slower, and at most 250 ms of lag is made
 * up later. Nothing here changes what the emulator computes: no event is added (the checks run between
 * instructions and inside IDLE's existing skip), only the host's sleeping.
 *
 * The socket is a Unix socket's path or tcp:PORT (127.0.0.1 only; src/sock.h). With --live-spare the emulator does
 * not wait for the server before it boots: it boots unseen, and connections are served from the fork point on.
 * Windows has no fork: there the booted process is itself the one session it serves ("sessions" below), and the
 * server keeps a second emulator booted as a spare, so a restart still takes no boot.
 */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <poll.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#endif
#include "emu.h"
#define SOCK_WHO "live"
#include "sock.h"

int emu_live;                       /* --live given */
int live_spare;                     /* --live-spare: the emulator does not wait for the server before it boots */
static char sock_path[512];
static u64 fork_at_ms = 6000;
static int listen_fd = -1, conn = -1;
static int session;                 /* 0 while booting (the zygote), else the session's number */
static char zygote_disk[600];
#ifndef _WIN32
static pid_t server_pid;            /* the parent at the start (live_init): the zygote ends when its parent is another */
#endif
static int skip_n;                  /* frame skipping (below): 1 = every frame */
static double slept;                /* wall seconds slept to keep pace (below) */
extern char emu_disk_dir[512];

static double wall (void)
{
  struct timespec t;
  clock_gettime (CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

/* ---------------------------------------------------------------- output */

static u8 *obuf;
static size_t olen, ocap;
static const char *state = "booting";   /* in every status line; "stopped" once live_end runs */

static void flush_out (void)
{
  while (olen && conn >= 0) {
    ssize_t w = sock_write (conn, obuf, olen);
    if (w > 0) { memmove (obuf, obuf + w, olen - w); olen -= w; continue; }
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    LOG ("live: the connection is gone (%s)\n", w < 0 ? strerror (errno) : "closed");
    sock_close (conn); conn = -1; olen = 0;
    /* as when a read finds it gone (read_in); not once live_end runs: it is reading the real reason (stop_why) */
    if (session && strcmp (state, "stopped")) emu_stop ("live: the connection is gone");
    return;
  }
}

static void send_msg (char type, const void *a, u32 alen, const void *b, u32 blen)
{
  if (conn < 0) return;
  size_t need = olen + 5 + alen + blen;
  if (need > ocap) { ocap = need * 2; obuf = realloc (obuf, ocap); }
  u32 len = alen + blen;
  obuf[olen] = type;
  memcpy (obuf + olen + 1, &len, 4);
  if (alen) memcpy (obuf + olen + 5, a, alen);
  if (blen) memcpy (obuf + olen + 5 + alen, b, blen);
  olen = need;
  flush_out ();
}

void live_log_line (const char *line)
{
  if (!emu_live || conn < 0 || olen > (8u << 20)) return;
  size_t n = strlen (line);
  while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
  send_msg ('L', line, n, 0, 0);
}

/* ---------------------------------------------------------------- frames */

static u64 last_frame_check, frames_sent;
static u64 sent_hash, checked_frames = ~0ull;
static u16 pix[480 * 256];
static u64 unit_frames;             /* frames the display thread handed to the display (below) */

/* (speed) a frame is looked at only when the display thread handed a new one (or on demand), the raw buffer hashed a
   word at a time, and turned into rows only when it changed */
static void frame_check (int force)
{
  if (!force && (unit_frames == checked_frames || emu_time - last_frame_check < CCLK_HZ / 120)) return;
  if (conn < 0 || olen) return;              /* the last one is still on its way: this one waits */
  last_frame_check = emu_time;
  checked_frames = unit_frames;
  u32 fb = emu_frame_addr ();
  u8 *p = mem_ptr (fb), *q = mem_ptr (fb + 480 * 256 * 2 - 1);
  if (!p || q != p + 480 * 256 * 2 - 1) return;
  const u64 *w = (const u64 *) p;
  u64 h = 1469598103934665603ull ^ fb;
  for (int i = 0; i < 480 * 256 * 2 / 8; i++) h = (h ^ w[i]) * 1099511628211ull;
  if (h == sent_hash && !force) return;
  sent_hash = h;
  /* the unit's frame: 480 columns of 256 pixels, the screen's x = 479 - column, y 0..215 shown */
  const u16 *src = (const u16 *) p;
  for (int x = 0; x < 480; x++) {
    const u16 *col = src + ((479 - x) << 8);
    for (int y = 0; y < 216; y++) pix[y * 480 + x] = col[y];
  }
  u32 ms = emu_time / (CCLK_HZ / 1000);
  send_msg ('F', &ms, 4, pix, 480 * 216 * 2);
  frames_sent++;
}

/* ---------------------------------------------------------------- sound
 * Every block SPORT0 sends (64 frames at 44.1 kHz) goes, as 16-bit stereo, into the session's audio.wav (its header
 * kept valid as it grows) and to the server in 'A' messages of 8 blocks (the unit's ms, then the frames). */
extern void (*sport_out) (u32 cfg, u32 desc);
int sport_block_lr (int16_t *out);
static FILE *wav;
static u64 wav_frames, wav_hdr_at;
static int16_t abuf[8 * 64 * 2];
static int ablocks;
static void wav_header (void)
{
  if (!wav) return;
  u32 data = (u32) (wav_frames * 4), riff = 36 + data, fmt = 16, rate = 44100, brate = 44100 * 4;
  u16 pcm = 1, ch = 2, align = 4, bits = 16;
  long at = ftell (wav);
  fseek (wav, 0, SEEK_SET);
  fwrite ("RIFF", 1, 4, wav); fwrite (&riff, 4, 1, wav); fwrite ("WAVEfmt ", 1, 8, wav); fwrite (&fmt, 4, 1, wav);
  fwrite (&pcm, 2, 1, wav); fwrite (&ch, 2, 1, wav); fwrite (&rate, 4, 1, wav); fwrite (&brate, 4, 1, wav);
  fwrite (&align, 2, 1, wav); fwrite (&bits, 2, 1, wav); fwrite ("data", 1, 4, wav); fwrite (&data, 4, 1, wav);
  fseek (wav, at > 44 ? at : 44, SEEK_SET);
  fflush (wav);
}
static void send_msg (char type, const void *a, u32 alen, const void *b, u32 blen);
static int tx_peak;                 /* the loudest sample sent since the last status, of 32767 */
static double tx_sq; static u64 tx_n;
static void live_sound (u32 cfg, u32 desc)
{
  int16_t blk[256 * 2];
  int n = sport_block_lr (blk);
  if (n != 64) return;
  for (int i = 0; i < 2 * n; i++) {
    int v = blk[i] < 0 ? -blk[i] : blk[i];
    if (v > tx_peak) tx_peak = v;
    tx_sq += (double) blk[i] * blk[i];
  }
  tx_n += 2 * n;
  if (wav) {
    fwrite (blk, 4, n, wav);
    wav_frames += n;
    if (wav_frames - wav_hdr_at >= 22050) { wav_hdr_at = wav_frames; wav_header (); }
  }
  memcpy (abuf + ablocks * 128, blk, sizeof (int16_t) * 128);
  if (++ablocks == 8) {
    u32 ms = emu_time / (CCLK_HZ / 1000);
    if (olen < (2u << 20)) send_msg ('A', &ms, 4, abuf, sizeof abuf);
    ablocks = 0;
  }
}

/* ---------------------------------------------------------------- status */

static double last_status_wall, stat_wall0;
static u64 stat_time0, stat_insns0;
/* the unit's own display rate: frames the display thread hands to the display (0x8c0e0bf4 stores the frame for the
   panel at 0x8401afb4), counted against the unit's time */
static u64 fps_frames0, fps_time0;
static double unit_fps;
static int h_frame_handed (u32 pc, void *a) { unit_frames++; return 0; }

/* the key thread's queue (firmware-facts.md): 256 records of 16 bytes at 0x8497c7f4, its two indexes at +0x1000
   and +0x1004 */
static u64 stuck_since;
static int key_queue (void)
{
  u32 a = mem_read32 (0x8497c7f4 + 0x1000), b = mem_read32 (0x8497c7f4 + 0x1004);
  return (int) ((b - a) & 255);
}

static void status (int force)
{
  double now = wall ();
  if (!force && now - last_status_wall < 0.25) return;
  extern int hle_input_pending (void);
  extern char hle_input_last[64];
  extern int hle_task_where (const char *name, char *out, int max);
  int kq = session ? key_queue () : 0, pend = session ? hle_input_pending () : 0;
  if (kq || pend) { if (!stuck_since) stuck_since = emu_time ? emu_time : 1; }
  else stuck_since = 0;
  u64 stuck_ms = stuck_since ? (emu_time - stuck_since) / (CCLK_HZ / 1000) : 0;
  char where[120] = "";
  if (stuck_ms >= 1000) hle_task_where ("Keyhandler", where, sizeof where);
  double dt = now - stat_wall0;
  double speed = dt > 0 ? (double) (emu_time - stat_time0) / CCLK_HZ / dt : 0;
  double mips = dt > 0 ? (emu_insns - stat_insns0) / dt / 1e6 : 0;
  if (now - stat_wall0 > 1.0) { stat_wall0 = now; stat_time0 = emu_time; stat_insns0 = emu_insns; }
  if (emu_time - fps_time0 >= CCLK_HZ / 2) {
    unit_fps = (double) (unit_frames - fps_frames0) * CCLK_HZ / (double) (emu_time - fps_time0);
    fps_frames0 = unit_frames; fps_time0 = emu_time;
  }
  last_status_wall = now;
  /* the sound sent since the last status: peak and RMS in dB of full scale (-120 for silence) */
  double pk = tx_peak ? 20 * log10 (tx_peak / 32768.0) : -120, rms = tx_n && tx_sq > 0 ? 10 * log10 (tx_sq / tx_n / (32768.0 * 32768.0)) : -120;
  tx_peak = 0; tx_sq = 0; tx_n = 0;
  char js[800];
  int n = snprintf (js, sizeof js, "{\"state\":\"%s\",\"session\":%d,\"unit_ms\":%llu,\"speed\":%.3f,\"mips\":%.1f,"
                    "\"frames\":%llu,\"pid\":%d,\"last\":\"%s\",\"kq\":%d,\"pending\":%d,\"stuck_ms\":%llu,"
                    "\"keythread\":\"%s\",\"tx_peak_db\":%.1f,\"tx_rms_db\":%.1f,\"unit_fps\":%.1f,\"skip\":%d}", state, session, (unsigned long long) (emu_time / (CCLK_HZ / 1000)),
                    speed, mips, (unsigned long long) frames_sent, (int) getpid (), hle_input_last, kq, pend,
                    (unsigned long long) stuck_ms, where, pk, rms, unit_fps, skip_n);
  send_msg ('S', js, n, 0, 0);
}

/* ---------------------------------------------------------------- input */

void hle_input_live (int kind, int a, int b);     /* src/hle_input.c: 0 down, 1 up, 2 turn */
static char ibuf[4096];
static size_t ilen;

static void take_line (char *l)
{
  int a = 0, b = 0;
  if (!strncmp (l, "quit", 4)) { emu_stop ("live: quit"); return; }
  if (!session) { LOG ("live: input while booting, not taken: %s\n", l); return; }
  if (sscanf (l, "down %d", &a) == 1) hle_input_live (0, a, 0);
  else if (sscanf (l, "up %d", &a) == 1) hle_input_live (1, a, 0);
  else if (sscanf (l, "turn %d %d", &a, &b) == 2) hle_input_live (2, a, b);
  else LOG ("live: what is '%s'?\n", l);
}

static void read_in (void)
{
  if (conn < 0) return;
  for (;;) {
    ssize_t r = sock_read (conn, ibuf + ilen, sizeof ibuf - 1 - ilen);
    if (r > 0) {
      ilen += r;
      char *nl;
      while ((nl = memchr (ibuf, '\n', ilen))) {
        *nl = 0;
        take_line (ibuf);
        size_t used = nl + 1 - ibuf;
        memmove (ibuf, nl + 1, ilen - used);
        ilen -= used;
      }
      if (ilen == sizeof ibuf - 1) ilen = 0;
      continue;
    }
    if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
      LOG ("live: the server closed the connection\n");
      sock_close (conn); conn = -1;
      if (session) emu_stop ("live: the server closed the session");
    }
    return;
  }
}

/* wait up to `secs` on the host for input (or for the output to drain) */
static void wait_io (double secs)
{
  if (secs > 0) slept += secs;
  if (conn < 0) { if (secs > 0) usleep ((useconds_t) (secs * 1e6)); return; }
  int ms = (int) (secs * 1000 + 0.5);
  int r = sock_wait (conn, olen != 0, ms < 0 ? 0 : ms);
  if (r & 1) read_in ();
  if (r & 2) flush_out ();
}

/* ---------------------------------------------------------------- pacing */

static double wall0;
static u64 unit0;
static int paced;
static double slept;                /* wall seconds slept to keep pace */

/* ---------------------------------------------------------------- frame skipping
 * When the host cannot keep the unit at real time, the display's TE pulse is given 1 time in skip_n (60, 30, 20 or 15
 * frames a second of the unit's time): the display thread then draws that much less and the rest goes to the sound
 * and the keys. Looked at every half second of the wall clock: behind real time, one more left out; sleeping more than
 * 30% of the time to keep pace, one fewer. --live-frames full turns it off (every pulse, as on the unit). */
int live_frame_skip = 1;
static int skip_n = 1, te_count;
static double skip_wall0, skip_slept0;
static u64 skip_time0;
static int live_te_gate (void) { return (te_count++ % skip_n) == 0; }
static void skip_adapt (void)
{
  double now = wall ();
  if (now - skip_wall0 < 0.5) return;
  double dt = now - skip_wall0, speed = (double) (emu_time - skip_time0) / CCLK_HZ / dt, sleep = (slept - skip_slept0) / dt;
  if (speed < 0.95 && skip_n < 4) skip_n++;
  else if (sleep > 0.30 && skip_n > 1) skip_n--;
  skip_wall0 = now; skip_slept0 = slept; skip_time0 = emu_time;
}

static double ahead (u64 t) { return (double) (t - unit0) / CCLK_HZ - (wall () - wall0); }

static void pace_to (u64 t)
{
  if (!paced) return;
  for (;;) {
    double a = ahead (t);
    if (a < -0.25) { wall0 = wall () - (double) (t - unit0) / CCLK_HZ - 0.25; return; }
    if (a <= 0.0005) return;
    wait_io (a > 0.02 ? 0.02 : a);
    frame_check (0);
    status (0);
    if (conn < 0 && session) return;
  }
}

/* ---------------------------------------------------------------- sessions */

#ifndef _WIN32
static void become_session (int fd)
{
  conn = fd;
  int sz = 4 << 20;
  setsockopt (conn, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
  fcntl (conn, F_SETFL, fcntl (conn, F_GETFL) | O_NONBLOCK);
  if (listen_fd >= 0) { close (listen_fd); listen_fd = -1; }
  signal (SIGCHLD, SIG_DFL);
  session = (int) getpid ();
  char dir[700], disk[800], p[800];
  snprintf (dir, sizeof dir, "%s/s-%d", emu_out_dir, (int) getpid ());
  mkdir (dir, 0755);
  snprintf (disk, sizeof disk, "%s/disk", dir);
#ifdef __APPLE__
  if (clonefile (zygote_disk, disk, 0))         /* an instant APFS copy; a plain copy when it cannot be made */
#endif
  {
    char cmd[2000];
#ifdef __APPLE__
    snprintf (cmd, sizeof cmd, "cp -R '%s' '%s'", zygote_disk, disk);
#else
    /* GNU cp: a reflink where the file system has them (Btrfs, XFS), and holes kept holes (a .emmc.img with tapes) */
    snprintf (cmd, sizeof cmd, "cp -a --reflink=auto --sparse=always '%s' '%s'", zygote_disk, disk);
#endif
    if (system (cmd)) { fprintf (stderr, "live: could not copy the disk\n"); _exit (3); }
  }
  extern int hle_fs_rebase (const char *);
  int bad = hle_fs_rebase (disk);
  snprintf (p, sizeof p, "%s/emu.log", dir);
  if (emu_log) fclose (emu_log);
  emu_log = fopen (p, "w");
  snprintf (p, sizeof p, "%s/stdout.txt", dir);
  freopen (p, "w", stdout);
  setvbuf (stdout, 0, _IOLBF, 0);
  snprintf (p, sizeof p, "%s/stderr.txt", dir);
  freopen (p, "w", stderr);
  extern void hle_boot_log_reopen (const char *dir);
  hle_boot_log_reopen (dir);
  snprintf (emu_out_dir, sizeof emu_out_dir, "%s", dir);
  LOG ("live: session %d from the unit's %.3f s, disk %s (%d file(s) not opened again)\n", session,
       (double) emu_time / CCLK_HZ, disk, bad);
  snprintf (p, sizeof p, "%s/audio.wav", dir);
  wav = fopen (p, "w+b");
  wav_frames = wav_hdr_at = 0;
  wav_header ();
  sport_out = live_sound;
  state = "running";
  paced = 1;
  if (live_frame_skip) {
    extern int (*te_gate) (void);
    te_gate = live_te_gate;
    skip_n = 1; skip_wall0 = wall (); skip_slept0 = slept; skip_time0 = emu_time;
  }
  wall0 = wall ();
  unit0 = emu_time;
  stat_wall0 = wall0; stat_time0 = emu_time; stat_insns0 = emu_insns;
  sent_hash = 0;
  frame_check (1);
  status (1);
}

/* the zygote: fork a session for every connection; never returns in the parent */
static void zygote (void)
{
  signal (SIGCHLD, SIG_IGN);       /* sessions are not waited for */
  LOG ("live: booted at the unit's %.3f s; waiting for sessions on %s\n", (double) emu_time / CCLK_HZ, sock_path);
  fflush (emu_log);
  for (;;) {
    struct pollfd p = { listen_fd, POLLIN, 0 };
    int r = poll (&p, 1, 1000);
    if (getppid () != server_pid) _exit (0);  /* the server is gone (an orphan's new parent need not be 1 on Linux) */
    if (r <= 0) continue;
    int c = accept (listen_fd, 0, 0);
    if (c < 0) continue;
    fflush (stdout); if (emu_log) fflush (emu_log);
    pid_t pid = fork ();
    if (pid == 0) { become_session (c); return; }
    close (c);
  }
}

static void fork_point (void)
{
  fflush (stdout);
  if (emu_log) fflush (emu_log);
  extern void hle_boot_log_flush (void);
  hle_boot_log_flush ();
  snprintf (zygote_disk, sizeof zygote_disk, "%s", emu_disk_dir);
  if (conn >= 0) {
    state = "ready";
    status (1);
    while (olen && conn >= 0) wait_io (0.05);    /* the boot's last messages go before the fork */
    pid_t pid = fork ();
    if (pid == 0) { become_session (conn); return; }
    close (conn); conn = -1;
  }
  session = 0;
  zygote ();
}
#else
/* Windows has no fork: the process that booted is itself the one session it serves, on the disk and in the folder it
   was started with (--disk, --out: whoever starts it gives each emulator its own; nothing is copied or opened again
   here). At the fork point it keeps the boot's connection when it has one, as the first session does on the other
   hosts. Started with --live-spare it has none and waits there, frozen at the booted moment, for the one connection
   it will serve: the live server keeps one such spare, so a restart still takes no boot (tools/live_server.py). */
int win_parent_gone (void);         /* win/win_compat.c: the process that started this one has ended */

static void become_session (int fd)
{
  conn = fd;
  sock_sndbuf (conn, 4 << 20);
  sock_nonblock (conn);
  if (listen_fd >= 0) { sock_close (listen_fd); listen_fd = -1; }
  session = (int) getpid ();
  LOG ("live: session %d from the unit's %.3f s, disk %s\n", session, (double) emu_time / CCLK_HZ, emu_disk_dir);
  char p[800];
  snprintf (p, sizeof p, "%s/audio.wav", emu_out_dir);
  wav = fopen (p, "w+b");
  wav_frames = wav_hdr_at = 0;
  wav_header ();
  sport_out = live_sound;
  state = "running";
  paced = 1;
  if (live_frame_skip) {
    extern int (*te_gate) (void);
    te_gate = live_te_gate;
    skip_n = 1; skip_wall0 = wall (); skip_slept0 = slept; skip_time0 = emu_time;
  }
  wall0 = wall ();
  unit0 = emu_time;
  stat_wall0 = wall0; stat_time0 = emu_time; stat_insns0 = emu_insns;
  sent_hash = 0;
  frame_check (1);
  status (1);
}

static void fork_point (void)
{
  fflush (stdout);
  if (emu_log) fflush (emu_log);
  extern void hle_boot_log_flush (void);
  hle_boot_log_flush ();
  if (conn >= 0) {
    state = "ready";
    status (1);
  } else {
    LOG ("live: booted at the unit's %.3f s; waiting for the session's connection on %s\n", (double) emu_time / CCLK_HZ, sock_path);
    fflush (emu_log);
    sock_nonblock (listen_fd);
    while (conn < 0) {
      if (sock_wait (listen_fd, 0, 1000) & 1) conn = sock_accept (listen_fd);
      if (conn < 0 && win_parent_gone ()) _exit (0);        /* the server is gone */
    }
  }
  become_session (conn);
}
#endif

/* ---------------------------------------------------------------- the run loop's calls */

/* every 65536 instructions */
void live_poll (void)
{
  if (!session && emu_time >= fork_at_ms * (CCLK_HZ / 1000)) { fork_point (); return; }
  wait_io (0);
  frame_check (0);
  status (0);
  if (paced && live_frame_skip) skip_adapt ();
  if (paced) {
    double a = ahead (emu_time);
    if (a > 0.002) pace_to (emu_time);
    else if (a < -0.25) wall0 = wall () - (double) (emu_time - unit0) / CCLK_HZ - 0.25;
  }
}

/* inside IDLE, before the clock jumps to the next event at `t` */
void live_idle (u64 t)
{
  frame_check (0);
  if (paced) pace_to (t);
}

/* the end of a session or of the boot: say why */
void live_end (const char *why)
{
  if (!emu_live) return;
  wav_header ();
  state = "stopped";
  status (1);
  char js[700];
  int n = snprintf (js, sizeof js, "{\"state\":\"stopped\",\"why\":\"");
  for (const char *c = why; *c && n < (int) sizeof js - 4; c++) if (*c != '"' && *c != '\\') js[n++] = *c;
  n += snprintf (js + n, sizeof js - n, "\"}");
  send_msg ('S', js, n, 0, 0);
  for (int i = 0; i < 40 && olen && conn >= 0; i++) wait_io (0.05);
}

void live_init (const char *path, u64 fork_ms)
{
  emu_live = 1;
  fork_at_ms = fork_ms;
#ifndef _WIN32
  server_pid = getppid ();
#endif
  snprintf (sock_path, sizeof sock_path, "%s", path);
  listen_fd = sock_listen (sock_path, 8);
  if (listen_fd < 0) { perror (sock_path); exit (2); }
#ifdef SIGPIPE
  signal (SIGPIPE, SIG_IGN);
#endif
#ifdef _WIN32
  { void win_live_init (void); win_live_init (); }      /* win/win_compat.c: waits of a millisecond, the parent's handle */
#endif
  if (!live_spare) {
    fprintf (stderr, "live: waiting for the server on %s\n", sock_path);
    conn = sock_accept (listen_fd);
    if (conn < 0) { perror ("accept"); exit (2); }
    sock_sndbuf (conn, 4 << 20);
    sock_nonblock (conn);
  } else fprintf (stderr, "live: a spare: it boots unseen, and sessions are served on %s\n", sock_path);
  extern void hle_input_live_init (void);
  hle_input_live_init ();
  hook_add (0x8c0e0bf4, h_frame_handed, 0, "live: a frame handed to the display");
  stat_wall0 = wall ();
  status (1);
}
