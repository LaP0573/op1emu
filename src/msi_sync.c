/* open-field emulator, emulator-fidelity (2026-11-30): --msi yaffs. The firmware's own yaffs2 runs on the emulated
 * card (src/msi.c), so the host folder (--disk) is no longer what the firmware reads. This file lays the folder's files
 * onto the card WITH THE FIRMWARE'S OWN yaffs CALLS, right behind its mount, so the card's layout is exactly what TE's
 * yaffs and TE's driver make (chunk size, tags, block order: nothing of the format is written here).
 *
 * How: a hook at the mount's return. If the folder differs from what the card holds (a manifest beside the card's file:
 * DISK/.emmc-yaffs.manifest, a content hash, the size and the path of every file put there), the main thread is made to
 * call yaffs_mkdir_reldir, yaffs_open_reldir, yaffs_write, yaffs_close, yaffs_unlink_reldir (addresses as src/hle_fs.c
 * names them) for each difference, one call after the other, each returning to a spare address (three padding NOPs
 * behind the driver's last function) where the next is set up. Then the mount's caller goes on. A file the firmware
 * itself changed on the card is left alone unless the folder's copy changed too. The data waits in spare main memory
 * (0x8a000000, 64 KiB; put back to what it held).
 *
 * The first sync of a whole disk takes the unit's time for writing it (minutes of the unit's time): do it once with
 * --msi-sync-only (the emulator stops when the card is in step) and run on clones of that disk; a later run then only
 * moves what a preparation changed. With nothing to move, no time passes and no call is made.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <dirent.h>
#include <sys/stat.h>
#include "emu.h"

extern char emu_disk_dir[512];
extern int msi_mode;
int msi_sync_only;

#define Y_MOUNT   0x8c0a43d4u
#define Y_OPEN    0x8c0a57a0u
#define Y_CLOSE   0x8c0a4d2cu
#define Y_WRITE   0x8c0a5204u
#define Y_UNLINK  0x8c0a38acu
#define Y_MKDIR   0x8c0a4074u
#define Y_SYNC    0x8c0a44aau     /* yaffs_sync (path): the wrapper of 0x8c0a43f0 (device, path) */
#define Y_UNMOUNT 0x8c0a467cu     /* yaffs_unmount2 (path, force): the wrapper of 0x8c0a45b4 (device, path, force) */
#define Y_ERROR   0x8c0a2900u
#define SPARE_PC  0x8c061074u     /* a padding NOP behind the driver's code: never run by the firmware */
#define BUF       0x8a000000u
#define BUFN      0x10000u

struct ent { char *path; u64 hash, size; int dir, op; };   /* op: 0 nothing, 1 write, 2 unlink, 3 mkdir */
static struct ent *host, *card;
static int n_host, n_card;

static u64 file_hash (const char *p, u64 *size)
{
  u64 h = 1469598103934665603ull; *size = 0;
  FILE *f = fopen (p, "rb");
  if (!f) return 0;
  static u8 b[1 << 16]; size_t n;
  while ((n = fread (b, 1, sizeof b, f)) > 0) {
    *size += n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { u64 w; memcpy (&w, b + i, 8); h = (h ^ w) * 1099511628211ull; }
    for (; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
  }
  fclose (f);
  return h;
}
static int cmp_ent (const void *a, const void *b) { return strcmp (((const struct ent *) a)->path, ((const struct ent *) b)->path); }
static void walk (const char *rel)
{
  char p[1200];
  snprintf (p, sizeof p, "%s/%s", emu_disk_dir, rel);
  DIR *d = opendir (p);
  if (!d) return;
  struct dirent *e;
  while ((e = readdir (d))) {
    /* Never the firmware's: the host's own entries, and at the disk's root the card's own files (.emmc.img, its map,
       the manifest). Every other name goes onto the card, the ones with a dot first too: the base keeps its state in
       user/pf/.sounds, .options, .engines and .seq (until 2026-11-30 every such name was left out, so a start on the
       card had no ride and no option). */
    if (!strcmp (e->d_name, ".") || !strcmp (e->d_name, "..") || !strcmp (e->d_name, ".DS_Store")) continue;
    if (!*rel && !strncmp (e->d_name, ".emmc", 5)) continue;
    char r[1000], hp[1200];
    snprintf (r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
    snprintf (hp, sizeof hp, "%s/%s", emu_disk_dir, r);
    struct stat st;
    if (stat (hp, &st)) continue;
    host = realloc (host, (n_host + 1) * sizeof *host);
    struct ent *x = &host[n_host++];
    memset (x, 0, sizeof *x);
    x->path = strdup (r);
    if (S_ISDIR (st.st_mode)) { x->dir = 1; walk (r); }
    else if (S_ISREG (st.st_mode)) x->hash = file_hash (hp, &x->size);
  }
  closedir (d);
}
static void manifest_path (char *p, size_t n) { snprintf (p, n, "%s/.emmc-yaffs.manifest", emu_disk_dir); }
static void manifest_read (void)
{
  char p[700], line[1400];
  manifest_path (p, sizeof p);
  FILE *f = fopen (p, "r");
  if (!f) return;
  while (fgets (line, sizeof line, f)) {
    unsigned long long h, s; int dir, k = 0;
    if (sscanf (line, "%d %llx %llu %n", &dir, &h, &s, &k) < 3 || !k) continue;
    line[strcspn (line, "\n")] = 0;
    card = realloc (card, (n_card + 1) * sizeof *card);
    card[n_card++] = (struct ent) { strdup (line + k), h, s, dir, 0 };
  }
  fclose (f);
}
static void manifest_write (void)
{
  char p[700];
  manifest_path (p, sizeof p);
  FILE *f = fopen (p, "w");
  if (!f) return;
  for (int i = 0; i < n_host; i++) fprintf (f, "%d %llx %llu %s\n", host[i].dir, (unsigned long long) host[i].hash, (unsigned long long) host[i].size, host[i].path);
  fclose (f);
}

/* ---- the calls */
static u32 ret_pc, ret_r0, mount_rets;
static u8 *buf_keep;
static int step_i, phase, cur_fd, failed;
static FILE *cur_f;
static u64 done_files, done_bytes, done_dirs, done_unlinks, t0_cycles, t0_insns;
static struct ent *cur;

static void fwcall (u32 fn, u32 r0, u32 r1, u32 r2, u32 a4)
{
  SPREG -= 0x20;
  mem_write32 (SPREG + 12, a4);
  DREG (0) = r0; DREG (1) = r1; DREG (2) = r2;
  RETSREG = SPARE_PC;
  PCREG = fn;
}
static u32 put_path (const char *rel)
{
  char p[1100];
  snprintf (p, sizeof p, *rel ? "/yaffs2/%s" : "/yaffs2", rel);
  mem_write_buf (BUF + BUFN - 0x800, p, (u32) strlen (p) + 1);
  return BUF + BUFN - 0x800;
}
/* set up the next call; 0 when all is done */
static int next_call (u32 r0)
{
  for (;;) {
    switch (phase) {
    case 0:                                                 /* the next entry */
      if (step_i >= n_host + n_card) { phase = 20; continue; }
      cur = step_i < n_card ? &card[step_i] : &host[step_i - n_card];
      step_i++;
      if (cur->op == 2) { phase = 10; fwcall (Y_UNLINK, 0, put_path (cur->path), 0, 0); return 1; }
      if (cur->op == 3) { phase = 11; fwcall (Y_MKDIR, 0, put_path (cur->path), 0x1ff, 0); return 1; }
      if (cur->op == 1) {
        char hp[1200];
        snprintf (hp, sizeof hp, "%s/%s", emu_disk_dir, cur->path);
        cur_f = fopen (hp, "rb");
        if (!cur_f) { LOG ("msi-sync: cannot read %s\n", hp); failed++; continue; }
        phase = 1; fwcall (Y_OPEN, 0, put_path (cur->path), 0x241, 0x180); return 1;   /* O_CREAT | O_TRUNC | O_WRONLY, read and write */
      }
      continue;
    case 1:                                                 /* the open's answer */
      cur_fd = (int) r0;
      if (cur_fd < 0) { LOG ("msi-sync: the open of %s answered %d\n", cur->path, cur_fd); failed++; fclose (cur_f); cur_f = 0; phase = 0; continue; }
      phase = 2;
      /* fall through */
    case 2: case 3: {                                       /* a write's answer, then the next piece */
      static u8 b[BUFN - 0x1000];
      if (phase == 3 && (int) r0 <= 0) { LOG ("msi-sync: a write to %s answered %d\n", cur->path, (int) r0); failed++; fclose (cur_f); cur_f = 0; phase = 4; fwcall (Y_CLOSE, (u32) cur_fd, 0, 0, 0); return 1; }
      size_t n = fread (b, 1, sizeof b, cur_f);
      if (n > 0) { mem_write_buf (BUF, b, (u32) n); done_bytes += n; phase = 3; fwcall (Y_WRITE, (u32) cur_fd, BUF, (u32) n, 0); return 1; }
      fclose (cur_f); cur_f = 0;
      phase = 4; fwcall (Y_CLOSE, (u32) cur_fd, 0, 0, 0); return 1;
    }
    case 4: done_files++; phase = 0; continue;
    case 10: if ((int) r0 < 0) LOG ("msi-sync: the unlink of %s answered %d\n", cur->path, (int) r0); done_unlinks++; phase = 0; continue;
    case 11: done_dirs++; phase = 0; continue;              /* a folder that is there already answers -1: fine */
    case 20: phase = 21; if (getenv ("MSI_SYNC_NO_FLUSH")) continue; fwcall (Y_SYNC, put_path (""), 0, 0, 0); return 1;
    case 21:                                                /* --msi-sync-only: unmount, so the card holds yaffs's checkpoint as after a clean power-off */
      phase = 22; if (!msi_sync_only || getenv ("MSI_SYNC_NO_UNMOUNT")) continue;
      fwcall (Y_UNMOUNT, put_path (""), 1, 0, 0); return 1;
    case 22: if (msi_sync_only) LOG ("msi-sync: the unmount answered %d\n", (int) r0); return 0;
    }
  }
}
static void finish (void)
{
  mem_write_buf (BUF, buf_keep, BUFN); free (buf_keep);
  manifest_write ();
  LOG ("msi-sync: the card is in step with %s: %llu files written (%llu bytes), %llu folders made, %llu files removed, %d failures; %.3f s of the unit's time, %llu instructions\n",
       emu_disk_dir, done_files, done_bytes, done_dirs, done_unlinks, failed, (double) (emu_time - t0_cycles) / CCLK_HZ, emu_insns - t0_insns);
  fprintf (stderr, "msi-sync: %llu files (%llu bytes) written to the card, %llu removed, %d failures, %.3f s of the unit's time\n",
           done_files, done_bytes, done_unlinks, failed, (double) (emu_time - t0_cycles) / CCLK_HZ);
  DREG (0) = ret_r0; PCREG = ret_pc;
  if (msi_sync_only) emu_stop ("the card is in step with the folder (--msi-sync-only)");
}
static int h_spare (u32 pc, void *a)
{
  SPREG += 0x20;
  if (!next_call (DREG (0))) finish ();
  return 1;
}
static int h_mount_entry (u32 pc, void *a)
{
  static int hooked;
  int h_mount_done (u32, void *);
  mount_rets = RETSREG;
  if (!hooked++) hook_add (mount_rets, h_mount_done, 0, "the mount's return (--msi yaffs: the folder onto the card)");
  return 0;
}
int h_mount_done (u32 pc, void *a)
{
  static int ran;
  if (ran++) return 0;
  if ((int) DREG (0) < 0) { LOG ("msi-sync: the mount answered %d: nothing is moved\n", (int) DREG (0)); return 0; }
  walk ("");
  qsort (host, n_host, sizeof *host, cmp_ent);
  manifest_read ();
  int todo = 0;
  for (int i = 0; i < n_host; i++) {
    struct ent k = { host[i].path }, *c = n_card ? bsearch (&k, card, n_card, sizeof *card, cmp_ent) : 0;
    if (host[i].dir) host[i].op = c && c->dir ? 0 : 3;
    else host[i].op = c && !c->dir && c->hash == host[i].hash && c->size == host[i].size ? 0 : 1;
    if (host[i].op) todo++;
  }
  /* what the card holds and the folder no longer has: removed (files only; a folder is left) */
  for (int i = n_card - 1; i >= 0; i--) {
    struct ent k = { card[i].path };
    if (!card[i].dir && !(n_host && bsearch (&k, host, n_host, sizeof *host, cmp_ent))) { card[i].op = 2; todo++; }
  }
  LOG ("msi-sync: the folder %s has %d entries, the card's manifest %d; %d to move\n", emu_disk_dir, n_host, n_card, todo);
  if (!todo) { if (msi_sync_only) emu_stop ("the card is in step with the folder already (--msi-sync-only)"); return 0; }
  if (!mem_ptr (BUF) || !mem_ptr (BUF + BUFN - 1)) { LOG ("msi-sync: no memory at %08x\n", BUF); return 0; }
  buf_keep = malloc (BUFN); mem_read_buf (BUF, buf_keep, BUFN);
  ret_pc = pc; ret_r0 = DREG (0); t0_cycles = emu_time; t0_insns = emu_insns;
  step_i = 0; phase = 0;
  if (!next_call (0)) { finish (); return 1; }
  return 1;
}
void msi_sync_init (void)
{
  hook_add (Y_MOUNT, h_mount_entry, 0, "yaffs_mount (--msi yaffs: runs; its return is watched)");
  hook_add (SPARE_PC, h_spare, 0, "msi-sync: a call's return");
}
