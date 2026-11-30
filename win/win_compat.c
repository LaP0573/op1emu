/* The POSIX calls the emulator's sources use, over Win32 and the C runtime. Compiled with win_compat.h. */
#include <windows.h>
#include <stdarg.h>
#undef open
#undef rename
#undef setvbuf

/* Before main: every file opened in binary mode, stdout and stderr too (the outputs are byte for byte the Mac's). */
__attribute__((constructor)) static void win_binary_mode (void)
{
  _set_fmode (_O_BINARY);
  _setmode (_fileno (stdout), _O_BINARY);
  _setmode (_fileno (stderr), _O_BINARY);
}

int op1_open (const char *path, int flags, ...)
{
  int mode = 0;
  if (flags & _O_CREAT) {
    va_list ap;
    va_start (ap, flags);
    mode = va_arg (ap, int) & (_S_IREAD | _S_IWRITE);
    va_end (ap);
    if (!mode) mode = _S_IREAD | _S_IWRITE;
  }
  return _open (path, flags, mode);
}

/* The eMMC image's descriptor is touched by nothing else (src/hle_dev.c: open, pread, pwrite, close), so the
   file position these leave behind does not matter. */
ssize_t pread (int fd, void *buf, size_t n, off_t at)
{
  if (_lseeki64 (fd, at, SEEK_SET) < 0) return -1;
  return _read (fd, buf, (unsigned) n);
}

ssize_t pwrite (int fd, const void *buf, size_t n, off_t at)
{
  if (_lseeki64 (fd, at, SEEK_SET) < 0) return -1;
  return _write (fd, buf, (unsigned) n);
}

int op1_rename (const char *from, const char *to)
{
  if (MoveFileExA (from, to, MOVEFILE_REPLACE_EXISTING)) return 0;
  switch (GetLastError ()) {
  case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
  case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: errno = EACCES; break;
  case ERROR_ALREADY_EXISTS: errno = EEXIST; break;
  default: errno = EIO;
  }
  return -1;
}

/* Line buffering is full buffering here, and a size of 0 stops the program. A stream asked to be line buffered is
   left unbuffered instead: each line reaches its file at once, as on the Mac, and none is lost when the run is ended
   from outside. */
int op1_setvbuf (FILE *f, char *buf, int mode, size_t size)
{
  if (mode == _IONBF || mode == _IOLBF) return setvbuf (f, 0, _IONBF, 0);
  return setvbuf (f, buf, _IOFBF, buf || size >= 2 ? size : 1 << 16);
}

/* directories: "." and ".." come back too, as on POSIX */
#include <dirent.h>
struct op1_dir {
  HANDLE h;
  WIN32_FIND_DATAA fd;
  int first;
  struct dirent e;
};

DIR *opendir (const char *path)
{
  char pat[1024];
  if (snprintf (pat, sizeof pat, "%s/*", path) >= (int) sizeof pat) { errno = ENAMETOOLONG; return 0; }
  DIR *d = calloc (1, sizeof *d);
  if (!d) return 0;
  d->h = FindFirstFileA (pat, &d->fd);
  if (d->h == INVALID_HANDLE_VALUE) {
    errno = GetLastError () == ERROR_ACCESS_DENIED ? EACCES : ENOENT;
    free (d);
    return 0;
  }
  d->first = 1;
  return d;
}

struct dirent *readdir (DIR *d)
{
  if (d->first) d->first = 0;
  else if (!FindNextFileA (d->h, &d->fd)) return 0;
  snprintf (d->e.d_name, sizeof d->e.d_name, "%s", d->fd.cFileName);
  return &d->e;
}

int closedir (DIR *d)
{
  FindClose (d->h);
  free (d);
  return 0;
}
