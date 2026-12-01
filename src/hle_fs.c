/* open-field emulator: the unit's disk, served from a host folder (emulator/disk) in place of yaffs2 on the eMMC.
 *
 * The firmware's yaffs2 (ext/yaffs2/direct/yaffsfs.c) is hooked at its public functions. TE's own file layer
 * (0x8c051b58..0x8c052080, the functions docs/firmware-interfaces.md lists) calls the "reldir" form with the root
 * object for a relative path and the plain form for a path that starts with '/', and the plain form only moves its
 * arguments and calls the reldir form with 0; so the reldir forms and the functions on a handle are hooked.
 * How each address was named is in research/emulator.md ("The disk").
 */
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include "emu.h"

char emu_disk_dir[512] = "disk";
static int last_error;
static u64 fs_calls[64];

/* Linux errno numbers, which yaffs keeps negated as its last error */
static int lx_errno (int e)
{
  switch (e) {
  case ENOENT: return 2;
  case EBADF: return 9;
  case EACCES: return 13;
  case EEXIST: return 17;
  case ENOTDIR: return 20;
  case EISDIR: return 21;
  case EINVAL: return 22;
  case ENOSPC: return 28;
  case ENOTEMPTY: return 39;
  case ENAMETOOLONG: return 36;
  default: return 22;
  }
}
static void fail (int e) { last_error = -lx_errno (e); }

/* a firmware path to a host path: "/yaffs2/user/pk" and "user/pk" are the same file */
static int host_path (u32 addr, char *out, int max, char *fw)
{
  char p[600];
  mem_read_str (addr, p, sizeof p);
  if (fw) strcpy (fw, p);
  const char *q = p;
  if (!strncmp (q, "/yaffs2", 7) && (q[7] == '/' || q[7] == 0)) q += 7;
  while (*q == '/') q++;
  if (strstr (q, "..")) return -1;
  snprintf (out, max, "%s/%s", emu_disk_dir, q);
  int n = strlen (out);
  while (n > 0 && out[n - 1] == '/' && n > (int) strlen (emu_disk_dir) + 1) out[--n] = 0;
  return 0;
}

static void ret (u32 v) { DREG (0) = v; PCREG = RETSREG; }
static void ret64 (u64 v) { DREG (0) = (u32) v; DREG (1) = (u32) (v >> 32); PCREG = RETSREG; }

/* ---------------------------------------------------------------- handles */
#define NFD 64
static struct { int fd; char path[600]; } fds[NFD];
static int fd_new (int hostfd, const char *path)
{
  for (int i = 0; i < NFD; i++) if (!fds[i].fd) { fds[i].fd = hostfd + 1; snprintf (fds[i].path, 600, "%s", path); return i; }
  return -1;
}
static int fd_host (u32 h) { return h < NFD && fds[h].fd ? fds[h].fd - 1 : -1; }

#define DIR_BASE 0x83f00000u     /* scratch DDR for directory handles; no firmware code names it (emulator.md) */
#define DIR_SIZE 0x200
#define NDIR 64
static struct { DIR *d; char path[600]; char **names; int n, next; } dirs[NDIR];

/* ---------------------------------------------------------------- the functions */

/* 0x8c0a57a0 yaffs_open_reldir (reldir, path, oflag, mode): mode is the fourth argument, on the stack */
static int h_open (u32 pc, void *a)
{
  char hp[600], fw[600];
  u32 oflag = DREG (2), mode = mem_read32 (SPREG + 12);
  fs_calls[0]++;
  if (host_path (DREG (1), hp, sizeof hp, fw)) { fail (ENOENT); ret (-1); return 1; }
  int fl = (oflag & 3) == 0 ? O_RDONLY : (oflag & 3) == 1 ? O_WRONLY : O_RDWR;
  if (oflag & 0x40) fl |= O_CREAT;
  if (oflag & 0x80) fl |= O_EXCL;
  if (oflag & 0x200) fl |= O_TRUNC;
  if (oflag & 0x400) fl |= O_APPEND;
  struct stat st;
  if (!stat (hp, &st) && S_ISDIR (st.st_mode) && (oflag & 3)) { fail (EISDIR); ret (-1); return 1; }
  int h = open (hp, fl, 0644);
  if (h < 0) {
    fail (errno);
    if (emu_verbose) LOG ("fs: open %s (flags %x) failed: %s\n", fw, oflag, strerror (errno));
    ret (-1); return 1;
  }
  int y = fd_new (h, fw);
  if (y < 0) { close (h); fail (EINVAL); ret (-1); return 1; }
  LOG ("fs: open %s flags %x mode %o -> %d\n", fw, oflag, mode, y);
  ret (y);
  return 1;
}

/* 0x8c0a4d2c yaffs_close (fd) */
static int h_close (u32 pc, void *a)
{
  u32 y = DREG (0);
  fs_calls[1]++;
  int h = fd_host (y);
  if (h < 0) { fail (EBADF); ret (-1); return 1; }
  close (h);
  if (emu_verbose) LOG ("fs: close fd %u (%s)\n", y, fds[y].path);
  fds[y].fd = 0;
  ret (0);
  return 1;
}

/* 0x8c0a4fc0 yaffs_read (fd, buffer, bytes) */
static int h_read (u32 pc, void *a)
{
  u32 y = DREG (0), buf = DREG (1), n = DREG (2);
  fs_calls[2]++;
  int h = fd_host (y);
  if (h < 0) { fail (EBADF); ret (-1); return 1; }
  u8 *tmp = malloc (n ? n : 1);
  ssize_t r = read (h, tmp, n);
  if (r > 0) mem_write_buf (buf, tmp, r);
  free (tmp);
  if (r < 0) { fail (errno); ret (-1); return 1; }
  if (emu_verbose) LOG ("fs: read fd %u (%s) %u bytes at %08x -> %zd (from %08x)\n", y, fds[y].path, n, buf, r, RETSREG);
  ret (r);
  return 1;
}

/* 0x8c0a5204 yaffs_write (fd, buffer, bytes) */
static int h_write (u32 pc, void *a)
{
  u32 y = DREG (0), buf = DREG (1), n = DREG (2);
  fs_calls[3]++;
  int h = fd_host (y);
  if (h < 0) { fail (EBADF); ret (-1); return 1; }
  u8 *tmp = malloc (n ? n : 1);
  mem_read_buf (buf, tmp, n);
  ssize_t r = write (h, tmp, n);
  free (tmp);
  if (r < 0) { fail (errno); ret (-1); return 1; }
  ret (r);
  return 1;
}

/* 0x8c0a3630 yaffs_lseek (fd, offset low, offset high, whence): the 64-bit place comes back in R1:R0 */
static int h_lseek (u32 pc, void *a)
{
  u32 y = DREG (0);
  int64_t off = (int64_t) ((u64) DREG (2) << 32 | DREG (1));
  int whence = mem_read32 (SPREG + 12);
  fs_calls[4]++;
  int h = fd_host (y);
  if (h < 0) { fail (EBADF); ret64 ((u64) -1); return 1; }
  off_t r = lseek (h, off, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
  if (r < 0) { fail (errno); ret64 ((u64) -1); return 1; }
  ret64 ((u64) r);
  return 1;
}

/* 0x8c0a3620 yaffs_flush (fd) */
static int h_flush (u32 pc, void *a) { fs_calls[5]++; ret (0); return 1; }

/* the yaffs_stat of the firmware: 56 bytes; st_mode at +8, st_size (64 bits) at +0x1c (read from file_size at
   0x8c051f9c, which reads the size at its buffer + 0x1c), the times at +0x2c, +0x30, +0x34 */
int emu_fs_fixed_times;    /* emulator-perf, --fixed-file-times: stat answers one fixed time for every file, so the
                              host's file times (a file the firmware writes gets the wall clock's) do not reach the
                              emulated memory and two runs are the same byte for byte (for --checkpoint) */
static void put_stat (u32 buf, struct stat *st, u32 ino)
{
  u8 b[56];
  memset (b, 0, sizeof b);
  u32 mode = (S_ISDIR (st->st_mode) ? 0040000 : 0100000) | 0777;
  u64 size = S_ISDIR (st->st_mode) ? 2048 : st->st_size;
  u32 w[14] = { 0, ino, mode, 1, 0, 0, 0, (u32) size, (u32) (size >> 32), 2048, (u32) ((size + 511) / 512),
                (u32) st->st_atime, (u32) st->st_mtime, (u32) st->st_ctime };
  if (emu_fs_fixed_times) w[11] = w[12] = w[13] = 1700000000u;
  memcpy (b, w, sizeof w);
  mem_write_buf (buf, b, sizeof b);
}

static u32 ino_of (const char *p)
{
  u32 h = 2166136261u;
  for (; *p; p++) h = (h ^ (u8) *p) * 16777619u;
  return (h & 0x7fffff) + 16;
}

/* 0x8c0a3d50 yaffs_lstat_reldir and 0x8c0a3d64 yaffs_stat_reldir (reldir, path, buffer) */
static int h_stat (u32 pc, void *a)
{
  char hp[600], fw[600];
  struct stat st;
  fs_calls[6]++;
  if (host_path (DREG (1), hp, sizeof hp, fw) || stat (hp, &st)) { fail (ENOENT); ret (-1); return 1; }
  put_stat (DREG (2), &st, ino_of (fw));
  ret (0);
  return 1;
}

/* 0x8c0a3f14 yaffs_access_reldir (reldir, path, amode): amode above 7 is EINVAL (read at 0x8c0a3f60), EACCES at
   its end */
static int h_access (u32 pc, void *a)
{
  char hp[600], fw[600];
  struct stat st;
  fs_calls[15]++;
  if (DREG (2) & ~7u) { fail (EINVAL); ret (-1); return 1; }
  if (host_path (DREG (1), hp, sizeof hp, fw) || stat (hp, &st)) { fail (ENOENT); ret (-1); return 1; }
  ret (0);
  return 1;
}

/* 0x8c0a38ac yaffs_unlink_reldir (reldir, path) */
static int h_unlink (u32 pc, void *a)
{
  char hp[600], fw[600];
  fs_calls[7]++;
  if (host_path (DREG (1), hp, sizeof hp, fw) || unlink (hp)) { fail (errno ? errno : ENOENT); ret (-1); return 1; }
  LOG ("fs: unlink %s\n", fw);
  ret (0);
  return 1;
}

/* 0x8c0a38d0 yaffs_rename_reldir (reldir, old, new) */
static int h_rename (u32 pc, void *a)
{
  char h1[600], h2[600], f1[600], f2[600];
  fs_calls[8]++;
  if (host_path (DREG (1), h1, sizeof h1, f1) || host_path (DREG (2), h2, sizeof h2, f2) || rename (h1, h2)) {
    fail (errno ? errno : ENOENT); ret (-1); return 1;
  }
  LOG ("fs: rename %s -> %s\n", f1, f2);
  ret (0);
  return 1;
}

/* 0x8c0a4074 yaffs_mkdir_reldir (reldir, path, mode) */
static int h_mkdir (u32 pc, void *a)
{
  char hp[600], fw[600];
  fs_calls[9]++;
  if (host_path (DREG (1), hp, sizeof hp, fw)) { fail (ENOENT); ret (-1); return 1; }
  if (mkdir (hp, 0755)) { fail (errno); ret (-1); return 1; }
  LOG ("fs: mkdir %s\n", fw);
  ret (0);
  return 1;
}

/* 0x8c0a4210 yaffs_rmdir_reldir (reldir, path) */
static int h_rmdir (u32 pc, void *a)
{
  char hp[600], fw[600];
  fs_calls[10]++;
  if (host_path (DREG (1), hp, sizeof hp, fw) || rmdir (hp)) { fail (errno ? errno : ENOENT); ret (-1); return 1; }
  LOG ("fs: rmdir %s\n", fw);
  ret (0);
  return 1;
}

static int name_cmp (const void *a, const void *b) { return strcmp (*(char **) a, *(char **) b); }

/* 0x8c0a4aa8 yaffs_opendir_reldir (reldir, path): a handle in the emulator's scratch memory */
static int h_opendir (u32 pc, void *a)
{
  char hp[600], fw[600];
  fs_calls[11]++;
  if (host_path (DREG (1), hp, sizeof hp, fw)) { fail (ENOENT); ret (0); return 1; }
  DIR *d = opendir (hp);
  if (!d) { fail (errno); ret (0); return 1; }
  int i;
  for (i = 0; i < NDIR && dirs[i].d; i++);
  if (i == NDIR) { closedir (d); fail (EINVAL); ret (0); return 1; }
  dirs[i].d = d;
  snprintf (dirs[i].path, 600, "%s", fw);
  dirs[i].n = 0; dirs[i].next = 0;
  dirs[i].names = malloc (sizeof (char *) * 4096);
  struct dirent *e;
  while ((e = readdir (d)) && dirs[i].n < 4096) {
    if (!strcmp (e->d_name, ".") || !strcmp (e->d_name, "..") || e->d_name[0] == '.') continue;
    if (!strcmp (fw, "") && !strcmp (e->d_name, "manifest.json")) continue;
    dirs[i].names[dirs[i].n++] = strdup (e->d_name);
  }
  qsort (dirs[i].names, dirs[i].n, sizeof (char *), name_cmp);
  u32 h = DIR_BASE + DIR_SIZE * i;
  mem_write32 (h, 0x4449524f);   /* 'DIRO' */
  ret (h);
  return 1;
}

static int dir_index (u32 h)
{
  if (h < DIR_BASE || h >= DIR_BASE + DIR_SIZE * NDIR || (h - DIR_BASE) % DIR_SIZE) return -1;
  int i = (h - DIR_BASE) / DIR_SIZE;
  return dirs[i].d ? i : -1;
}

/* 0x8c0a4bd0 yaffs_readdir (handle): the entry's name is 11 bytes in (docs/firmware-interfaces.md): d_ino, d_off,
   d_reclen (16 bits), d_type (8 bits), d_name */
static int h_readdir (u32 pc, void *a)
{
  fs_calls[12]++;
  int i = dir_index (DREG (0));
  if (i < 0) { fail (EBADF); ret (0); return 1; }
  if (dirs[i].next >= dirs[i].n) { ret (0); return 1; }
  const char *name = dirs[i].names[dirs[i].next++];
  char hp[1200];
  struct stat st;
  snprintf (hp, sizeof hp, "%s/%s/%s", emu_disk_dir, dirs[i].path, name);
  int isdir = !stat (hp, &st) && S_ISDIR (st.st_mode);
  u32 e = DREG (0) + 0x10;
  u8 b[0x1f0];
  memset (b, 0, sizeof b);
  u32 ino = ino_of (hp);
  memcpy (b, &ino, 4);
  u32 off = dirs[i].next;
  memcpy (b + 4, &off, 4);
  u16 reclen = 11 + strlen (name) + 1;
  memcpy (b + 8, &reclen, 2);
  b[10] = isdir ? 4 : 8;
  snprintf ((char *) b + 11, 256, "%s", name);
  mem_write_buf (e, b, sizeof b);
  ret (e);
  return 1;
}

/* 0x8c0a57d4 yaffs_closedir (handle) */
static int h_closedir (u32 pc, void *a)
{
  fs_calls[13]++;
  int i = dir_index (DREG (0));
  if (i < 0) { fail (EBADF); ret (-1); return 1; }
  closedir (dirs[i].d);
  for (int k = 0; k < dirs[i].n; k++) free (dirs[i].names[k]);
  free (dirs[i].names);
  dirs[i].d = 0;
  ret (0);
  return 1;
}

/* 0x8c0a4690 yaffs_freespace_reldir (reldir, path): 64 bits. The unit's own figure from its newest log
   ("yaffs 2078266 kB free", where kB = bytes / 1000), less what the emulated disk has grown since it was made. */
u64 emu_free_bytes = 2078266500ull;
static int h_freespace (u32 pc, void *a) { fs_calls[14]++; ret64 (emu_free_bytes); return 1; }

/* 0x8c0a2900 yaffs_get_error () */
static int h_get_error (u32 pc, void *a) { ret ((u32) last_error); return 1; }

/* 0x8d5014b4: the eMMC's start (RSI open, card identification, the checks of yaffs_te_drv.c:109-111): not run;
   0x8c0a43d4 yaffs_mount (path, read only, skip checkpoint): the disk is there; 0x8c0a731c yaffs_root (device):
   a root object for the relative paths, which the hooks ignore */
static int h_emmc_init (u32 pc, void *a) { LOG ("fs: the eMMC's start is not run (HLE disk)\n"); ret (0); return 1; }
static int mount_ret_armed;
static int h_mount_ret (u32 pc, void *a)
{
  if (mount_ret_armed) { mount_ret_armed = 0; LOG ("fs: the eMMC's start answered %d (--msi raw)\n", (int) DREG (0)); DREG (0) = 0; }
  return 0;
}
static int h_mount (u32 pc, void *a)
{
  char p[256];
  mem_read_str (DREG (0), p, sizeof p);
  LOG ("fs: mount %s -> 0 (HLE disk %s)\n", p, emu_disk_dir);
  { extern int msi_mode;
    if (msi_mode == 1) {   /* emulator-fidelity, --msi raw: the driver's start (yaffs's "initialise" of the device 0x8402189c) runs
                              in the mount's place; the mount's caller then gets 0 */
      static int hooked;
      mount_ret_armed = 1;
      if (!hooked++) hook_add (RETSREG, h_mount_ret, 0, "the mount's return (--msi raw)");
      DREG (0) = 0x8402189c; PCREG = 0x8d5014b4;
      return 1;
    } }
  ret (0);
  return 1;
}
static int h_root (u32 pc, void *a) { ret (DIR_BASE - 0x100); return 1; }
static int h_ok (u32 pc, void *a) { ret (0); return 1; }

/* yaffs functions not named yet: stop and say so */
static int h_unknown (u32 pc, void *a)
{
  emu_stop ("yaffs function %08x (%s) called from %08x, not done in the HLE disk", pc, (const char *) a, RETSREG);
  return 1;
}

/* --timing (src/timing.c): each yaffs call takes the unit's time. The hook does its work at once as before; then
   the wrapper tells the timing model what the call was (its kind, the bytes it moved, whether it wrote object
   headers), and the calling thread waits. Registered only with --timing: without it the hooks are as they were. */
extern int tm_dev;
void tm_yaffs (int kind, u32 bytes, const char *what);
enum { YF_OPEN, YF_OPEN_W, YF_CLOSE, YF_CLOSE_W, YF_READ, YF_WRITE, YF_SEEK, YF_STAT, YF_UNLINK, YF_RENAME, YF_MKDIR,
       YF_DIR, YF_SYNC, YF_OTHER, YF_DIR_LONG };
static int h_readdir (u32 pc, void *a);
struct tm_fs_hook { hook_fn fn; void *arg; const char *name; int kind; };
static struct tm_fs_hook tm_fs_hooks[64];
static int n_tm_fs_hooks;
static u8 fd_written[NFD];        /* a handle written since it was opened: its close writes the object's header */
static int tm_fs_wrap (u32 pc, void *a)
{
  struct tm_fs_hook *h = a;
  u32 r0 = DREG (0), r2 = DREG (2);
  int kind = h->kind;
  if (kind == YF_OPEN && (r2 & 0x243))          /* O_WRONLY / O_RDWR with O_CREAT / O_TRUNC: a header is written */
    kind = (r2 & 0x240) ? YF_OPEN_W : YF_OPEN;
  if (kind == YF_CLOSE && r0 < NFD && fd_written[r0]) { kind = YF_CLOSE_W; fd_written[r0] = 0; }
  int done = h->fn (pc, h->arg);
  if (!done || PCREG != RETSREG) return done;   /* (every hook here answers and returns) */
  int32_t got = (int32_t) DREG (0);
  u32 bytes = 0;
  if (kind == YF_READ || kind == YF_WRITE) bytes = got > 0 ? (u32) got : 0;
  if (kind == YF_WRITE && r0 < NFD && got > 0) fd_written[r0] = 1;
  if ((kind == YF_OPEN || kind == YF_OPEN_W) && got >= 0 && got < NFD) fd_written[got] = kind == YF_OPEN_W;
  if (got < 0 && kind != YF_READ && kind != YF_WRITE) kind = YF_STAT;   /* a failed call: its lookup only */
  /* yaffs keeps a name of up to 15 characters in RAM (YAFFS_SHORT_NAME_LENGTH); a longer one is in the object's
     header on the flash: readdir reads that header (a chunk) to answer it */
  if (h->fn == h_readdir && DREG (0)) {
    char nm[256];
    if (mem_read_str (DREG (0) + 11, nm, sizeof nm) > 15) kind = YF_DIR_LONG;
  }
  tm_yaffs (kind, bytes, h->name);
  return 1;
}
static void fs_hook (u32 pc, hook_fn fn, void *arg, const char *name, int kind)
{
  if (!tm_dev || kind < 0 || n_tm_fs_hooks >= 64) { hook_add (pc, fn, arg, name); return; }
  struct tm_fs_hook *h = &tm_fs_hooks[n_tm_fs_hooks++];
  *h = (struct tm_fs_hook) { fn, arg, name, kind };
  hook_add (pc, tm_fs_wrap, h, name);
}

void hle_fs_init (void)
{
  /* emulator-fidelity (--msi, src/msi.c): with "yaffs" the firmware's own yaffs runs on the card: no hook here at all;
     with "raw" the eMMC's start runs (the mount hook goes to it), yaffs stays the host folder */
  { extern int msi_mode; void msi_sync_init (void);
    if (msi_mode == 2) { msi_sync_init (); return; }
    if (msi_mode != 1) hook_add (0x8d5014b4, h_emmc_init, 0, "emmc_init"); }
  hook_add (0x8c0a43d4, h_mount, 0, "yaffs_mount");
  hook_add (0x8c0a731c, h_root, 0, "yaffs_root");
  hook_add (0x8c0a2900, h_get_error, 0, "yaffs_get_error");
  fs_hook (0x8c0a57a0, h_open, 0, "yaffs_open_reldir", YF_OPEN);
  fs_hook (0x8c0a4d2c, h_close, 0, "yaffs_close", YF_CLOSE);
  fs_hook (0x8c0a4fc0, h_read, 0, "yaffs_read", YF_READ);
  fs_hook (0x8c0a5204, h_write, 0, "yaffs_write", YF_WRITE);
  fs_hook (0x8c0a3630, h_lseek, 0, "yaffs_lseek", YF_SEEK);
  fs_hook (0x8c0a3620, h_flush, 0, "yaffs_flush", YF_STAT);
  fs_hook (0x8c0a3d50, h_stat, 0, "yaffs_lstat_reldir", YF_STAT);
  fs_hook (0x8c0a3d64, h_stat, 0, "yaffs_stat_reldir", YF_STAT);
  fs_hook (0x8c0a38ac, h_unlink, 0, "yaffs_unlink_reldir", YF_UNLINK);
  fs_hook (0x8c0a38d0, h_rename, 0, "yaffs_rename_reldir", YF_RENAME);
  fs_hook (0x8c0a4074, h_mkdir, 0, "yaffs_mkdir_reldir", YF_MKDIR);
  fs_hook (0x8c0a4210, h_rmdir, 0, "yaffs_rmdir_reldir", YF_UNLINK);
  fs_hook (0x8c0a4aa8, h_opendir, 0, "yaffs_opendir_reldir", YF_DIR);
  fs_hook (0x8c0a4bd0, h_readdir, 0, "yaffs_readdir", YF_DIR);
  fs_hook (0x8c0a57d4, h_closedir, 0, "yaffs_closedir", YF_DIR);
  fs_hook (0x8c0a4690, h_freespace, 0, "yaffs_freespace_reldir", YF_STAT);
  fs_hook (0x8c0a43f0, h_ok, 0, "yaffs_sync (GUESS)", YF_SYNC);
  hook_add (0x8c0a45b4, h_ok, 0, "yaffs_unmount2 (GUESS)");
  fs_hook (0x8c0a3f14, h_access, 0, "yaffs_access_reldir", YF_STAT);
  /* 0x8c0a3e28 yaffs_utime_reldir (reldir, path, {actime, modtime}): its caller at 0x8c052212 passes the times
     it took from an lstat; -36 (ENAMETOOLONG) at its start. Answered "done" and the host file left alone. */
  fs_hook (0x8c0a3e28, h_ok, 0, "yaffs_utime_reldir", YF_STAT);
  /* 0x8c0a44c0 (via 0x8c0a4560 ("/yaffs2", 75)): called from the main thread's event loop between its delays
     (0x8c0b2ee2): taken as yaffs_do_background_gc (path, urgency) (GUESS). Nothing to collect here. */
  hook_add (0x8c0a44c0, h_ok, 0, "yaffs_do_background_gc (GUESS)");
  /* 0x8c0a8cd8 (device): walks the list at device+0xe24 (the device's dirty objects, a GUESS) and writes each back.
     The background worker calls it through te-drv's sync (0x8d501a18) with the device at [0x84021858]. The HLE
     disk has no yaffs device (its fields are never set up), so the walk never ended: nothing to write back here */
  hook_add (0x8c0a8cd8, h_ok, 0, "yaffs: write back the device's objects (GUESS)");
  hook_add (0x8c0a5220, h_unknown, "yaffs_open_sharing_reldir called directly", "yaffs ?");
}

void hle_fs_report (void)
{
  static const char *names[] = { "open", "close", "read", "write", "lseek", "flush", "stat", "unlink", "rename",
                                 "mkdir", "rmdir", "opendir", "readdir", "closedir", "freespace", "access" };
  for (int i = 0; i < 16; i++) if (fs_calls[i]) LOG ("fs: %-9s %llu calls\n", names[i], (unsigned long long) fs_calls[i]);
}

/* live mode (src/live.c): a session forked from the booted emulator works on its own copy of the disk. Every file
   the firmware holds open is opened again in the copy, at the same place, under the same host descriptor. */
int hle_fs_rebase (const char *new_dir)
{
  int bad = 0;
  snprintf (emu_disk_dir, sizeof emu_disk_dir, "%s", new_dir);
  for (int i = 0; i < NFD; i++) {
    if (!fds[i].fd) continue;
    int old = fds[i].fd - 1;
    int fl = fcntl (old, F_GETFL);
    off_t at = lseek (old, 0, SEEK_CUR);
    char hp[700];
    const char *q = fds[i].path;
    if (!strncmp (q, "/yaffs2", 7) && (q[7] == '/' || q[7] == 0)) q += 7;
    while (*q == '/') q++;
    snprintf (hp, sizeof hp, "%s/%s", emu_disk_dir, q);
    int h = open (hp, fl < 0 ? O_RDONLY : (fl & (O_ACCMODE | O_APPEND)));
    if (h < 0) { LOG ("live: could not open %s again in the copy: %s\n", hp, strerror (errno)); bad++; continue; }
    if (at >= 0) lseek (h, at, SEEK_SET);
    dup2 (h, old);
    close (h);
  }
  return bad;
}
