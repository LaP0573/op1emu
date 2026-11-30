/* open-field emulator: a USB MIDI link to the emulated unit (off unless asked for).
 *
 *   --usb-midi-socket PATH   a Unix socket at PATH: one client at a time talks to the unit as to a MIDI port (raw MIDI
 *                            bytes both ways: what the client writes is what a Mac app sends to the unit's port, what
 *                            it reads is what the unit sends). No system-wide port is made. "%p" in PATH is the
 *                            process id (the live view's sessions each make their own).
 *   --usb-midi-port NAME     a CoreMIDI virtual port (a source and a destination) named NAME, for apps of this Mac
 *                            (Chrome's Web MIDI, the install page). Refused when NAME holds "op-1", "op1" or "op 1" in
 *                            any case: the install page and our scripts take the first port named like the real unit.
 *                            CoreMIDI is loaded only then (dlopen), never otherwise.
 * Without either nothing here runs: no hook, no event, no register model (every run is the same as before).
 *
 * How the unit does USB MIDI (OS 1.7.3; research/knowledge/os/midi-usb.md, "USB MIDI in the firmware"):
 *   - The USB controller is the BF707's USB0 at 0x200d0000 (a Mentor MUSB core, its registers 8 and 16 bits wide), driven
 *     by Micro Digital's smxUSBD ("smxUSBD-Blackfin7"). Its interrupt is SEC source 77 (0x8c08febc, "USBD Blackfin7
 *     ISR"), its DMA's 78 (0x8c08feec, "USBD DMA ISR"). The interrupt reads INTRUSB/INTRTX/INTRRX (+0x0a, +0x02,
 *     +0x04): the MIDI and audio endpoints (TX 5 and 7, RX 6 and 8) are served in the interrupt itself, the rest
 *     (endpoint 0, bus events) in the task "smxUSBD-Blackfin" (0x8c08fe64), woken by a semaphore.
 *   - TE's own function driver (its state at [0x08014f84]) has the audio and MIDI interfaces: MIDI OUT is endpoint 8
 *     (host to unit), MIDI IN endpoint 0x87 (unit to host), bulk, 512 bytes. A finished OUT transfer on 8 sets the
 *     state's +8 to the data and calls TE's event handler [+0x158] (0x8d4e59f8, smx_usb.cpp) with (0, 2, bytes); a
 *     finished IN transfer on 0x87 calls it with (0, 9, bytes). [0x84009cd8] is 1 once the host configured the device
 *     (TE's device event 6), 0 after a bus reset (event 4).
 *   - Event 2 copies at most 512 bytes into 0x11900388 (0x8c09088c) and hands them to UsbMidi's receive function
 *     [0x8401bd88] = 0x8fc8e0a8 (id 0xa5bd0000, data, bytes): 4-byte USB-MIDI packets, cable 0 only. Channel messages go
 *     on to the MIDI parser 0x8fc8dda4 at once; SysEx (CIN 4..7) is gathered in 0x848ea444 (128 KiB) and marked
 *     complete; the main thread's loop (0x8c0b2e6a -> 0x8fc8e590) hands a complete one to the SysEx handler
 *     0x8fc8daae (where open-field's door stands), one a turn.
 *   - Out: midi_out (0x8d4e5cb8, index, packets, bytes) writes packets into the ring 0x849a947c (0x2000 words) and
 *     starts a transfer (0x8d4e5942): at most 64 words, through the ring's send function [ring + 0xc] = 0x8c091e40
 *     (TE's IN endpoint send). Event 9 (the transfer done) moves the ring on and starts the next.
 *
 * The emulator's level (HLE at TE's USB glue, not a register model of the MUSB): the host has configured the device
 * (the emulator sets [0x84009cd8] = 1 once TE's driver is up, as TE's event 6 does); the emulator answers TE's IN
 * endpoint send itself (0x8c091e40: the bytes go to the client, the transfer is "done" 250 us later), and delivers
 * both the done transfer (event 9) and received packets (event 2, 512 bytes at most a time) by raising the USB
 * interrupt, SEC source 77: in its handler (0x8c08febc) the emulator calls TE's event handler as the controller's
 * interrupt does on the unit, in the same context (IVG11), and returns "handled". smxUSBD's own endpoint code, the
 * controller's registers and enumeration (endpoint 0) are not modelled. The USB device state smxUSBD keeps
 * ([[0x84009910] + 8], 6 when configured) is left as the boot leaves it, so USB audio stays idle.
 *
 * The client's MIDI bytes become USB-MIDI packets as a host's driver makes them (cable 0, the CIN of each message;
 * SysEx three bytes a packet). The unit's packets become MIDI bytes again. With no client connected the unit's
 * output is read and dropped (a host's driver reads the endpoint whether an app listens or not).
 *
 * Time: the link is paced to the wall clock while a client is connected (batch runs; the live view paces itself):
 * the unit's clock never runs ahead of the Mac's, so the client's timeouts and the unit's mean the same. Nothing
 * the emulator computes depends on it but when bytes arrive.
 */
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <dlfcn.h>
#endif
#define SOCK_WHO "usbmidi"
#include "sock.h"
#include "emu.h"

const char *emu_usbmidi_socket, *emu_usbmidi_port;
int emu_usbmidi_on;
extern int emu_live;

/* the firmware's places (OS 1.7.3) */
#define FD_STATE     0x08014f84u   /* TE's USB function driver: its state (+8 the received data, +0x158 the event handler) */
#define FD_RXDATA    0x8
#define FD_HANDLER   0x158
#define CONFIGURED   0x84009cd8u   /* TE's driver: 1 once the host configured the device (event 6), 0 at a bus reset (4) */
#define USB_MODE     0x8401bd68u   /* smx_usb.cpp: 1 the unit is a USB device, 2 a USB host */
#define RX_CALLBACK  0x8401bd88u   /* smx_usb.cpp: the MIDI receive function (UsbMidi's 0x8fc8e0a8) */
#define RING         0x849a947cu   /* smx_usb.cpp: the device's MIDI output ring */
#define RING_ON      (RING + 0x8018)
#define EP_SEND      0x8c091e40u   /* TE's MIDI IN endpoint send (port, data, bytes): answered here */
#define USB_ISR      0x8c08febcu   /* the USB controller's interrupt handler, SEC source 77 */
#define SID_USB      77
#define RX_STAGE     0x11900388u   /* smx_usb.cpp's 512-byte receive buffer */
#define EV_RX        2
#define EV_TX_DONE   9
#define RETURN_PC    0x0400ffd0u   /* a boot ROM address nothing uses: the calls made here return to it */
#define RX_MAX       512           /* the endpoint's packet size, and what event 2 copies at most */
#define TX_US        250           /* a transfer of the unit's (at most 256 bytes) is done this long after it was given:
                                      about 1 MB/s, the speed measured from the unit over USB MIDI (zcap, 2026-11-24) */
#define RX_US        125           /* a received packet every microframe at most while the host has some (4 MB/s) */
#define IDLE_US      1000          /* the link's look at the client when nothing is under way */

static int configured;
void usbmidi_report (void);
static u64 rx_bytes, rx_usb, tx_bytes, rx_calls, tx_calls, isr_entries, msgs_in, msgs_out;

/* ---------------------------------------------------------------- byte queues */
struct q { u8 *b; size_t len, cap, at; };
static void q_add (struct q *q, const void *p, size_t n)
{
  if (q->at && q->at == q->len) q->at = q->len = 0;
  if (q->len + n > q->cap) {
    if (q->at) { memmove (q->b, q->b + q->at, q->len - q->at); q->len -= q->at; q->at = 0; }
    if (q->len + n > q->cap) { q->cap = (q->len + n) * 2 + 4096; q->b = realloc (q->b, q->cap); }
  }
  memcpy (q->b + q->len, p, n);
  q->len += n;
}
static size_t q_size (struct q *q) { return q->len - q->at; }
static void q_drop (struct q *q, size_t n) { q->at += n; if (q->at >= q->len) q->at = q->len = 0; }
static void q_clear (struct q *q) { q->at = q->len = 0; }

static struct q rxq;     /* USB-MIDI packets for the unit */
static struct q txq;     /* MIDI bytes for the socket's client, not yet written */

/* ---------------------------------------------------------------- the host's MIDI bytes -> USB-MIDI packets (cable 0) */
static struct { u8 status, running, need, have, d[2]; u8 sx[3]; int sxn, in_sysex; } hp;
static void packet (u8 cin, u8 a, u8 b, u8 c) { u8 p[4] = { cin & 15, a, b, c }; q_add (&rxq, p, 4); }
static void host_byte (u8 x)
{
  if (x >= 0xf8) { if (x != 0xf9 && x != 0xfd) packet (0xf, x, 0, 0); return; }    /* real time, anywhere */
  if (hp.in_sysex) {
    if (x == 0xf7) {
      hp.sx[hp.sxn++] = x;
      packet (4 + hp.sxn, hp.sx[0], hp.sxn > 1 ? hp.sx[1] : 0, hp.sxn > 2 ? hp.sx[2] : 0);   /* CIN 5, 6, 7 */
      hp.sxn = 0; hp.in_sysex = 0; msgs_in++;
      return;
    }
    if (x < 0x80) {
      hp.sx[hp.sxn++] = x;
      if (hp.sxn == 3) { packet (4, hp.sx[0], hp.sx[1], hp.sx[2]); hp.sxn = 0; }
      return;
    }
    LOG ("usbmidi: a SysEx from the host ended by a status byte %02x, not F7: its last bytes dropped\n", x);
    hp.sxn = 0; hp.in_sysex = 0;
  }
  if (x == 0xf0) { hp.in_sysex = 1; hp.sx[0] = x; hp.sxn = 1; hp.running = 0; return; }
  if (x >= 0x80) {
    hp.have = 0;
    if (x < 0xf0) { hp.status = hp.running = x; hp.need = (x & 0xf0) == 0xc0 || (x & 0xf0) == 0xd0 ? 1 : 2; return; }
    hp.running = 0;
    switch (x) {
    case 0xf1: case 0xf3: hp.status = x; hp.need = 1; return;
    case 0xf2: hp.status = x; hp.need = 2; return;
    case 0xf6: packet (5, x, 0, 0); msgs_in++; hp.status = 0; return;
    default: hp.status = 0; return;                               /* F4, F5, a stray F7 */
    }
  }
  if (!hp.status) { if (!hp.running) return; hp.status = hp.running; hp.need = (hp.running & 0xf0) == 0xc0 || (hp.running & 0xf0) == 0xd0 ? 1 : 2; hp.have = 0; }
  hp.d[hp.have++] = x;
  if (hp.have < hp.need) return;
  u8 s = hp.status, cin = s >= 0xf0 ? (hp.need == 1 ? 2 : 3) : s >> 4;
  packet (cin, s, hp.d[0], hp.need > 1 ? hp.d[1] : 0);
  msgs_in++;
  hp.have = 0;
  hp.status = 0;                                                  /* running status: the next data bytes reuse hp.running */
}

/* ---------------------------------------------------------------- the transports */
static int listen_fd = -1, client = -1, pipe_rd = -1, pipe_wr = -1;
static pid_t sock_pid;
static char sock_path[600];

static void client_gone (const char *why)
{
  if (client < 0) return;
  sock_close (client); client = -1;
  q_clear (&txq);
  LOG ("usbmidi: %.3f s: the socket's client is gone (%s)\n", (double) emu_time / CCLK_HZ, why);
}

static void sock_open (void)
{
  if (listen_fd >= 0) sock_close (listen_fd);       /* after a fork: the parent's, not ours to unlink */
  listen_fd = -1;
  client_gone ("a new process");
  sock_pid = getpid ();
  char *p = sock_path;
  for (const char *s = emu_usbmidi_socket; *s && p < sock_path + sizeof sock_path - 16; s++)
    if (s[0] == '%' && s[1] == 'p') { p += sprintf (p, "%d", (int) sock_pid); s++; }
    else *p++ = *s;
  *p = 0;
  listen_fd = sock_listen (sock_path, 4);           /* a path too long for a Unix socket stops there, with its line */
  if (listen_fd < 0) {
    perror (sock_path);
    exit (2);
  }
  sock_nonblock (listen_fd);
  sock_cloexec (listen_fd);
#ifdef SIGPIPE
  signal (SIGPIPE, SIG_IGN);
#endif
  LOG ("usbmidi: the link listens on %s\n", sock_path);
  fprintf (stderr, "usbmidi: the unit's USB MIDI on the socket %s\n", sock_path);
}

#ifdef __APPLE__
/* CoreMIDI, loaded only for --usb-midi-port. Its read procedure runs on CoreMIDI's own thread: it only writes the bytes
   into a pipe, which the emulator's thread reads. */
typedef u32 MIDIRef;
#pragma pack(push, 4)
typedef struct { u64 timeStamp; u16 length; u8 data[256]; } MIDIPacketX;
typedef struct { u32 numPackets; MIDIPacketX packet[1]; } MIDIPacketListX;
#pragma pack(pop)
static struct {
  void *lib, *cf;
  int (*client_create) (const void *name, void *notify, void *ref, MIDIRef *out);
  int (*source_create) (MIDIRef client, const void *name, MIDIRef *out);
  int (*dest_create) (MIDIRef client, const void *name, void (*read) (const MIDIPacketListX *, void *, void *), void *ref, MIDIRef *out);
  int (*received) (MIDIRef src, const MIDIPacketListX *list);
  int (*endpoint_dispose) (MIDIRef e);
  int (*client_dispose) (MIDIRef c);
  MIDIPacketX *(*list_init) (MIDIPacketListX *l);
  MIDIPacketX *(*list_add) (MIDIPacketListX *l, unsigned long size, MIDIPacketX *cur, u64 time, unsigned long n, const u8 *data);
  const void *(*cfstr) (const void *alloc, const char *s, u32 enc);
  void (*cfrelease) (const void *o);
  MIDIRef client, src, dst;
  pid_t pid;
} cm;
static void cm_read (const MIDIPacketListX *l, void *ref, void *src)
{
  const MIDIPacketX *p = &l->packet[0];
  for (u32 i = 0; i < l->numPackets; i++) {
    for (size_t off = 0; off < p->length; ) {
      ssize_t w = write (pipe_wr, p->data + off, p->length - off);
      if (w > 0) off += w; else if (errno != EINTR) break;
    }
    p = (const MIDIPacketX *) (((uintptr_t) &p->data[p->length] + 3) & ~(uintptr_t) 3);    /* MIDIPacketNext (arm64) */
  }
}
static void cm_close (void)
{
  if (!cm.client || cm.pid != getpid ()) return;
  if (cm.src) cm.endpoint_dispose (cm.src);
  if (cm.dst) cm.endpoint_dispose (cm.dst);
  cm.client_dispose (cm.client);
  cm.client = cm.src = cm.dst = 0;
}
static void cm_open (void)
{
  cm.lib = dlopen ("/System/Library/Frameworks/CoreMIDI.framework/CoreMIDI", RTLD_NOW | RTLD_LOCAL);
  cm.cf = dlopen ("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW | RTLD_LOCAL);
  if (!cm.lib || !cm.cf) { fprintf (stderr, "usbmidi: CoreMIDI could not be loaded: %s\n", dlerror ()); exit (2); }
  *(void **) &cm.client_create = dlsym (cm.lib, "MIDIClientCreate");
  *(void **) &cm.source_create = dlsym (cm.lib, "MIDISourceCreate");
  *(void **) &cm.dest_create = dlsym (cm.lib, "MIDIDestinationCreate");
  *(void **) &cm.received = dlsym (cm.lib, "MIDIReceived");
  *(void **) &cm.endpoint_dispose = dlsym (cm.lib, "MIDIEndpointDispose");
  *(void **) &cm.client_dispose = dlsym (cm.lib, "MIDIClientDispose");
  *(void **) &cm.list_init = dlsym (cm.lib, "MIDIPacketListInit");
  *(void **) &cm.list_add = dlsym (cm.lib, "MIDIPacketListAdd");
  *(void **) &cm.cfstr = dlsym (cm.cf, "CFStringCreateWithCString");
  *(void **) &cm.cfrelease = dlsym (cm.cf, "CFRelease");
  if (!cm.client_create || !cm.source_create || !cm.dest_create || !cm.received || !cm.list_init || !cm.list_add || !cm.cfstr) {
    fprintf (stderr, "usbmidi: CoreMIDI's functions are not all there\n"); exit (2);
  }
  int fds[2];
  if (pipe (fds)) { perror ("pipe"); exit (2); }
  pipe_rd = fds[0]; pipe_wr = fds[1];
  fcntl (pipe_rd, F_SETFL, fcntl (pipe_rd, F_GETFL) | O_NONBLOCK);
  const void *name = cm.cfstr (0, emu_usbmidi_port, 0x08000100 /* kCFStringEncodingUTF8 */);
  int e1 = cm.client_create (name, 0, 0, &cm.client);
  int e2 = e1 ? e1 : cm.source_create (cm.client, name, &cm.src);
  int e3 = e2 ? e2 : cm.dest_create (cm.client, name, cm_read, 0, &cm.dst);
  if (cm.cfrelease) cm.cfrelease (name);
  if (e3) { fprintf (stderr, "usbmidi: the CoreMIDI port could not be made (OSStatus %d)\n", e3); exit (2); }
  cm.pid = getpid ();
  atexit (cm_close);
  LOG ("usbmidi: the CoreMIDI port '%s' made (a source and a destination)\n", emu_usbmidi_port);
  fprintf (stderr, "usbmidi: the unit's USB MIDI as the CoreMIDI port '%s' (removed when the emulator ends)\n", emu_usbmidi_port);
}
static void cm_send (const u8 *b, size_t n)
{
  if (!cm.client || !n) return;
  static union { MIDIPacketListX l; u8 room[4096]; } u;
  MIDIPacketX *p = cm.list_init (&u.l);
  for (size_t at = 0; at < n; ) {
    size_t k = n - at > 256 ? 256 : n - at;
    MIDIPacketX *np = cm.list_add (&u.l, sizeof u, p, 0, k, b + at);
    if (!np) { cm.received (cm.src, &u.l); p = cm.list_init (&u.l); continue; }
    p = np;
    at += k;
  }
  if (u.l.numPackets) cm.received (cm.src, &u.l);
}
#else
/* no CoreMIDI on this host: --usb-midi-port is refused at the start (usbmidi_init) */
static struct { pid_t pid; } cm;
static void cm_close (void) { }
static void cm_open (void) { }
static void cm_send (const u8 *b, size_t n) { }
#endif

/* the unit's MIDI bytes to the host */
static void to_host (const u8 *b, size_t n)
{
  if (emu_usbmidi_port) cm_send (b, n);
  if (client >= 0) {
    if (q_size (&txq) > (16u << 20)) { LOG ("usbmidi: the client reads nothing: 16 MiB of the unit's MIDI dropped\n"); q_clear (&txq); }
    q_add (&txq, b, n);
  }
}
static void flush_client (void)
{
  while (client >= 0 && q_size (&txq)) {
    ssize_t w = sock_write (client, txq.b + txq.at, q_size (&txq));
    if (w > 0) { q_drop (&txq, w); continue; }
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    client_gone (w < 0 ? strerror (errno) : "closed");
  }
}
/* the transports are made at the link's first tick, in the process that runs the unit: in the live view each
   session (a process forked from the booted one) makes its own, the boot's process none (CoreMIDI is never
   loaded before a fork) */
static pid_t boot_pid, opened_pid;
static void transports (void)
{
  if (emu_live && getpid () == boot_pid) return;
  if (opened_pid != getpid ()) {
    opened_pid = getpid ();
    if (emu_usbmidi_socket) sock_open ();
  }
  /* the CoreMIDI port comes when the host has configured the device, as a Mac shows the unit's port, and goes with the
     process (a restart: it comes back with the next start) */
  if (emu_usbmidi_port && configured && cm.pid != getpid ()) cm_open ();
}
static void poll_io (void)
{
  transports ();
  if (emu_usbmidi_socket && listen_fd >= 0) {
    for (;;) {                                        /* a new connection: the first one in, the others told no */
      int c = sock_accept (listen_fd);
      if (c < 0) break;
      if (client >= 0) { sock_close (c); LOG ("usbmidi: a second client refused (one at a time)\n"); continue; }
      client = c;
      sock_nonblock (client);
      sock_cloexec (client);
      sock_sndbuf (client, 1 << 20);
      LOG ("usbmidi: %.3f s: a client connected to %s\n", (double) emu_time / CCLK_HZ, sock_path);
      void usbmidi_pace_restart (void);
      usbmidi_pace_restart ();
    }
    u8 buf[16384];
    while (client >= 0) {
      ssize_t r = sock_read (client, buf, sizeof buf);
      if (r > 0 && !configured) {                /* before the host has configured the device a Mac has no port to send
                                                    to: what a client writes then is dropped (after a restart too) */
        static u64 early;
        if (!early) LOG ("usbmidi: %.3f s: the device is not configured yet: the client's bytes are dropped until it is\n",
                         (double) emu_time / CCLK_HZ);
        early += r;
        continue;
      }
      if (r > 0) { for (ssize_t i = 0; i < r; i++) host_byte (buf[i]); rx_bytes += r; continue; }
      if (r == 0) { client_gone ("closed"); break; }
      if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) client_gone (strerror (errno));
      break;
    }
    flush_client ();
  }
#ifdef __APPLE__
  if (pipe_rd >= 0) {
    u8 buf[16384];
    for (;;) {
      ssize_t r = read (pipe_rd, buf, sizeof buf);
      if (r <= 0) break;
      if (!configured) continue;                 /* as above */
      for (ssize_t i = 0; i < r; i++) host_byte (buf[i]);
      rx_bytes += r;
    }
  }
#endif
}

/* ---------------------------------------------------------------- pacing (batch runs only: the live view paces itself) */
static double wall (void) { struct timespec t; clock_gettime (CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static double wall0;
static u64 unit0;
static int pacing;
void usbmidi_pace_restart (void) { wall0 = wall (); unit0 = emu_time; pacing = 1; }
static void pace (void)
{
  if (emu_live || !pacing || (client < 0 && !emu_usbmidi_port)) return;
  for (;;) {
    double ahead = (double) (emu_time - unit0) / CCLK_HZ - (wall () - wall0);
    if (ahead < -0.25) { wall0 = wall () - (double) (emu_time - unit0) / CCLK_HZ - 0.25; return; }
    if (ahead <= 0.001) return;
    double s = ahead > 0.02 ? 0.02 : ahead;
    int fd = client >= 0 ? client : pipe_rd;
    sock_wait (fd, 0, (int) (s * 1000 + 0.5));
    poll_io ();
  }
}

/* ---------------------------------------------------------------- calls into the firmware from the USB interrupt */
static struct bfin_cpu_state saved;
static int in_call, isr_busy;
static u32 isr_rets;
static int tx_out;               /* a transfer of the unit's is under way (its bytes) */
static u64 tx_done_at;
static int ev_id = -1;
static u64 ev_when;
static void tick (void *arg);
static void schedule (u64 when)
{
  if (ev_id >= 0 && ev_when <= when) return;
  if (ev_id >= 0) event_cancel (ev_id);
  ev_when = when;
  ev_id = event_at (when, tick, 0);
}

static void call_fw (u32 fn, u32 r0, u32 r1, u32 r2)
{
  saved = cpu->state;
  SPREG = (SPREG - 96) & ~3u;
  DREG (0) = r0; DREG (1) = r1; DREG (2) = r2;
  RETSREG = RETURN_PC;
  PCREG = fn;
  in_call = 1;
}
static int h_return (u32 pc, void *a)
{
  if (!in_call) { emu_stop ("usbmidi: a return to %08x with no call made", pc); return 1; }
  bu32 c0 = cpu->state.cycles[0], c1 = cpu->state.cycles[1], c2 = cpu->state.cycles[2];
  u32 ksp = cpu->state.ksp, usp = cpu->state.usp, seqstat = cpu->state.seqstat;
  cpu->state = saved;              /* as at the interrupt handler's entry: the hook looks for more */
  cpu->state.cycles[0] = c0; cpu->state.cycles[1] = c1; cpu->state.cycles[2] = c2;
  cpu->state.ksp = ksp; cpu->state.usp = usp; cpu->state.seqstat = seqstat;
  in_call = 0;
  return 1;
}

static int rx_ready (void) { return configured && q_size (&rxq) >= 4; }
static int tx_ready (void) { return tx_out && emu_time >= tx_done_at; }

/* the USB controller's interrupt (SEC source 77) */
static int h_isr (u32 pc, void *a)
{
  if (in_call) return 0;
  u32 fd = mem_read32 (FD_STATE), handler = fd ? mem_read32 (fd + FD_HANDLER) : 0;
  if (!isr_busy) {
    if (!handler || (!tx_ready () && !rx_ready ())) return 0;   /* not ours: the firmware's own handler runs */
    isr_busy = 1;
    isr_rets = RETSREG;
    isr_entries++;
  }
  if (tx_ready ()) {                             /* the IN transfer done: event 9 moves the ring on (and may send more) */
    u32 n = tx_out;
    tx_out = 0;
    tx_calls++;
    call_fw (handler, 0, EV_TX_DONE, n);
    return 1;
  }
  if (isr_busy == 1 && rx_ready ()) {            /* one OUT packet an interrupt, as the endpoint gives them */
    u32 n = q_size (&rxq) > RX_MAX ? RX_MAX : (u32) q_size (&rxq) & ~3u;
    mem_write_buf (RX_STAGE, rxq.b + rxq.at, n);
    mem_write32 (fd + FD_RXDATA, RX_STAGE);    /* the data's place; event 2 copies it to RX_STAGE: here onto itself */
    q_drop (&rxq, n);
    rx_calls++;
    rx_usb += n;
    isr_busy = 2;
    call_fw (handler, 0, EV_RX, n);
    return 1;
  }
  isr_busy = 0;                                  /* handled in the interrupt: return 1, as 0x8c08fb7c does then */
  DREG (0) = 1;
  PCREG = isr_rets;
  if (tx_out || rx_ready ()) schedule (tx_out ? tx_done_at : emu_time + (u64) RX_US * (CCLK_HZ / 1000000));
  return 1;
}

/* TE's MIDI IN endpoint send (port, data, bytes), from the ring's transfer start: the bytes go to the host */
static int h_send (u32 pc, void *a)
{
  u32 data = DREG (1), n = DREG (2);
  if (n > 4096) n = 4096;
  u8 p[4096], out[4096];
  mem_read_buf (data, p, n);
  size_t k = 0;
  for (u32 i = 0; i + 4 <= n; i += 4) {
    u8 cin = p[i] & 15, len;
    switch (cin) {
    case 2: case 6: case 0xc: case 0xd: len = 2; break;
    case 3: case 4: case 7: case 8: case 9: case 0xa: case 0xb: case 0xe: len = 3; break;
    case 5: case 0xf: len = 1; break;
    default: len = 0;                            /* 0 and 1: reserved */
    }
    if ((p[i] >> 4) != 0) len = 0;               /* cable 0 only, as the unit sends */
    static u8 seen[16];                          /* the first packet of each kind the unit sends, for the log */
    if (len && !seen[cin]++) LOG ("usbmidi: %.3f s: the unit's first USB-MIDI packet of CIN %x: %02x %02x %02x %02x\n",
                                  (double) emu_time / CCLK_HZ, cin, p[i], p[i + 1], p[i + 2], p[i + 3]);
    for (u8 j = 0; j < len; j++) out[k++] = p[i + 1 + j];
    if (cin >= 5 && cin <= 7) msgs_out++;
    else if (cin >= 8 || cin == 2 || cin == 3) msgs_out++;
  }
  to_host (out, k);
  tx_bytes += n;
  if (tx_out) LOG ("usbmidi: a send while a transfer was under way (%d bytes): both taken as one\n", tx_out);
  tx_out += n;
  tx_done_at = emu_time + (u64) TX_US * (CCLK_HZ / 1000000);
  schedule (tx_done_at);
  DREG (0) = 1;                                  /* given to the endpoint */
  PCREG = RETSREG;
  return 1;
}

/* A look, not a change: in which context the MIDI-in dispatcher (0x8f010940) and the SysEx handler (0x8fc8daae) run
   when the link brings messages (the first few calls: IPEND, the running task). The open question of midi-usb.md. */
static int h_where (u32 pc, void *a)
{
  static int n[2];
  int k = pc == 0x8fc8daae;
  if (n[k]++ < 3) {
    char name[20] = "";
    mem_read_str (mem_read32 (0x11802f24) + 52, name, sizeof name);
    LOG ("usbmidi: %.3f s: %s entered with IPEND %04x (%s), task '%s', from %08x\n", (double) emu_time / CCLK_HZ,
         k ? "the SysEx handler 0x8fc8daae" : "the MIDI-in dispatcher 0x8f010940", cec.ipend,
         cec.ipend & ~0x8010u ? "an interrupt" : "a task", name, RETSREG);
  }
  return 0;
}

/* ---------------------------------------------------------------- the link's clock */
static void tick (void *arg)
{
  ev_id = -1;
  poll_io ();
  pace ();
  if (!configured) {
    u32 fd = mem_read32 (FD_STATE);
    if (fd && mem_read32 (fd + FD_HANDLER) && mem_read32 (RX_CALLBACK) && mem_read8 (RING_ON) && mem_read32 (USB_MODE) == 1) {
      configured = 1;
      mem_write32 (CONFIGURED, 1);
      LOG ("usbmidi: %.3f s: the host configured the device (the emulator sets %08x = 1, as TE's event 6 does)\n",
           (double) emu_time / CCLK_HZ, CONFIGURED);
    }
  }
  if (tx_ready () || rx_ready ()) sec_raise (SID_USB);
  u64 next = emu_time + (u64) (rx_ready () ? RX_US : IDLE_US) * (CCLK_HZ / 1000000);
  if (tx_out && tx_done_at < next) next = tx_done_at > emu_time ? tx_done_at : emu_time + 1;
  schedule (next);
  flush_client ();
}

static int name_like_unit (const char *n)
{
  char low[256];
  int k = 0;
  for (; n[k] && k < 255; k++) low[k] = tolower ((unsigned char) n[k]);
  low[k] = 0;
  return strstr (low, "op-1") || strstr (low, "op1") || strstr (low, "op 1") || strstr (low, "op_1");
}

void usbmidi_init (void)
{
  if (!emu_usbmidi_socket && !emu_usbmidi_port) return;
  if (emu_usbmidi_port && (!*emu_usbmidi_port || name_like_unit (emu_usbmidi_port))) {
    fprintf (stderr, "usbmidi: the port name '%s' is refused: it must not look like the real unit's (no \"op-1\"); try OPF-EMU\n",
             emu_usbmidi_port);
    exit (2);
  }
#ifndef __APPLE__
  if (emu_usbmidi_port) {
    fprintf (stderr, "usbmidi: --usb-midi-port needs CoreMIDI: on this host use --usb-midi-socket\n");
    exit (2);
  }
#endif
  emu_usbmidi_on = 1;
  extern int emu_kb_handler, emu_restart_max;
  emu_kb_handler = 1;                            /* keys through the controller's handler: the door's T1 (hle_input.c) */
  if (emu_restart_max < 0) emu_restart_max = 1000;   /* the unit's restart boots it again (hle_dev.c) */
  boot_pid = getpid ();
  hook_add (EP_SEND, h_send, 0, "usbmidi: TE's MIDI IN endpoint send");
  hook_add (USB_ISR, h_isr, 0, "usbmidi: the USB interrupt");
  hook_add (RETURN_PC, h_return, 0, "usbmidi: return");
  hook_add (0x8f010940, h_where, 0, "usbmidi: where the dispatcher runs");
  hook_add (0x8fc8daae, h_where, 0, "usbmidi: where the SysEx handler runs");
  schedule ((u64) IDLE_US * (CCLK_HZ / 1000000));
}

/* hle_dev.c: the unit restarts as a new process: the socket's path is made again by it; the CoreMIDI port goes and
   comes back, as the unit's USB port does when it restarts */
void usbmidi_before_exec (void)
{
  if (!emu_usbmidi_on) return;
  usbmidi_report ();
  if (client >= 0) { flush_client (); sock_close (client); client = -1; }
  if (listen_fd >= 0) { sock_close (listen_fd); listen_fd = -1; }   /* the next start listens on the same address */
  cm_close ();
}

void usbmidi_report (void)
{
  if (!emu_usbmidi_on) return;
  LOG ("usbmidi: %llu byte(s) from the host (%llu message(s)), %llu USB byte(s) to the unit in %llu packet call(s); "
       "%llu USB byte(s) from the unit in %llu transfer(s) (%llu message(s)); %llu interrupt(s) taken; configured %d\n",
       (unsigned long long) rx_bytes, (unsigned long long) msgs_in, (unsigned long long) rx_usb,
       (unsigned long long) rx_calls, (unsigned long long) tx_bytes, (unsigned long long) tx_calls,
       (unsigned long long) msgs_out, (unsigned long long) isr_entries, configured);
  if (listen_fd >= 0 && sock_pid == getpid ()) sock_remove (sock_path);
}
