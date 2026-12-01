/* The few socket calls src/usbmidi.c and src/live.c make, under names of their own so that their call sites read the same
 * on every host.
 * An address is a Unix socket's path (POSIX hosts only) or "tcp:PORT" (127.0.0.1 only, any host). On POSIX each call is
 * the one call the code made before (read, write, close, accept, fcntl, setsockopt, poll); on Windows they are Winsock's,
 * and set errno as the call sites test it: nothing to read or a full send buffer is -1 with EAGAIN, a closed peer on
 * read is 0, any other failure is -1 with ECONNRESET. A socket stays an int (a Windows socket handle fits in 32 bits). */
#ifndef SOCK_H
#define SOCK_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifndef SOCK_WHO
#define SOCK_WHO "socket"        /* whose lines these are: the file that includes this says so first */
#endif

static int sock_tcp_port (const char *addr)          /* the port of "tcp:PORT"; 0 when addr is not that, -1 when the port is wrong */
{
  if (strncmp (addr, "tcp:", 4)) return 0;
  char *end;
  long p = strtol (addr + 4, &end, 10);
  if (end == addr + 4 || *end || p < 1 || p > 65535) { errno = EINVAL; return -1; }
  return (int) p;
}

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

static int sock_started;
static void sock_start (void)
{
  WSADATA d;
  if (sock_started) return;
  if (WSAStartup (MAKEWORD (2, 2), &d)) { fprintf (stderr, SOCK_WHO ": Winsock could not be started\n"); exit (2); }
  sock_started = 1;
}
static void sock_seterr (void)
{
  errno = WSAGetLastError () == WSAEWOULDBLOCK ? EAGAIN : ECONNRESET;
}

static int sock_listen (const char *addr, int backlog)
{
  int port = sock_tcp_port (addr);
  if (!port) {
    fprintf (stderr, SOCK_WHO ": a Unix socket's path is not taken on Windows: use tcp:PORT\n");
    errno = EINVAL;
    return -1;
  }
  if (port < 0) return -1;
  sock_start ();
  SOCKET s = socket (AF_INET, SOCK_STREAM, 0);
  if (s == INVALID_SOCKET) { errno = EACCES; return -1; }
  struct sockaddr_in a = { .sin_family = AF_INET };
  a.sin_port = htons ((u_short) port);
  a.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
  if (bind (s, (struct sockaddr *) &a, sizeof a) || listen (s, backlog)) {
    errno = WSAGetLastError () == WSAEADDRINUSE ? EADDRINUSE : EACCES;
    closesocket (s);
    return -1;
  }
  return (int) s;
}
static int sock_accept (int fd)
{
  SOCKET c = accept ((SOCKET) fd, 0, 0);
  if (c == INVALID_SOCKET) { sock_seterr (); return -1; }
  return (int) c;
}
static ssize_t sock_read (int fd, void *buf, size_t n)
{
  int r = recv ((SOCKET) fd, (char *) buf, n > 1u << 30 ? 1 << 30 : (int) n, 0);
  if (r >= 0) return r;
  sock_seterr ();
  return -1;
}
static ssize_t sock_write (int fd, const void *buf, size_t n)
{
  int r = send ((SOCKET) fd, (const char *) buf, n > 1u << 30 ? 1 << 30 : (int) n, 0);
  if (r >= 0) return r;
  sock_seterr ();
  return -1;
}
static void sock_close (int fd) { closesocket ((SOCKET) fd); }
static void sock_nonblock (int fd) { u_long on = 1; ioctlsocket ((SOCKET) fd, FIONBIO, &on); }
static inline void sock_cloexec (int fd) { SetHandleInformation ((HANDLE) (SOCKET) fd, HANDLE_FLAG_INHERIT, 0); }
static void sock_sndbuf (int fd, int bytes) { setsockopt ((SOCKET) fd, SOL_SOCKET, SO_SNDBUF, (const char *) &bytes, sizeof bytes); }
/* Waits up to ms for fd. Returns 1 when there is something to read (or the other side is gone), 2 when out was asked
   and the socket takes bytes again, 3 for both, 0 for neither. With no socket (fd < 0) it only waits. */
static int sock_wait (int fd, int out, int ms)
{
  if (fd < 0) { if (ms > 0) Sleep (ms); return 0; }       /* WSAPoll returns at once on no socket, where poll waits */
  WSAPOLLFD p = { (SOCKET) fd, POLLIN | (out ? POLLOUT : 0), 0 };
  if (WSAPoll (&p, 1, ms) <= 0) return 0;
  return ((p.revents & (POLLIN | POLLHUP | POLLERR)) ? 1 : 0) | ((p.revents & POLLOUT) ? 2 : 0);
}
static inline void sock_remove (const char *addr) { }       /* nothing to remove: no Unix socket's file */

#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static int sock_listen (const char *addr, int backlog)
{
  int port = sock_tcp_port (addr), s;
  if (port < 0) return -1;
  if (port) {
    s = socket (AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt (s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET };
    a.sin_port = htons ((unsigned short) port);
    a.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
    if (bind (s, (struct sockaddr *) &a, sizeof a) || listen (s, backlog)) { int e = errno; close (s); errno = e; return -1; }
    return s;
  }
  struct sockaddr_un a = { .sun_family = AF_UNIX };
  if (strlen (addr) >= sizeof a.sun_path) {
    fprintf (stderr, SOCK_WHO ": the socket's path is too long (a Unix socket's path has at most %d bytes): %s\n",
             (int) sizeof a.sun_path - 1, addr);
    exit (2);
  }
  snprintf (a.sun_path, sizeof a.sun_path, "%s", addr);
  unlink (addr);
  s = socket (AF_UNIX, SOCK_STREAM, 0);
  if (s < 0 || bind (s, (struct sockaddr *) &a, sizeof a) || listen (s, backlog)) return -1;
  return s;
}
static int sock_accept (int fd) { return accept (fd, 0, 0); }
static ssize_t sock_read (int fd, void *buf, size_t n) { return read (fd, buf, n); }
static ssize_t sock_write (int fd, const void *buf, size_t n) { return write (fd, buf, n); }
static void sock_close (int fd) { close (fd); }
static void sock_nonblock (int fd) { fcntl (fd, F_SETFL, fcntl (fd, F_GETFL) | O_NONBLOCK); }
static inline void sock_cloexec (int fd) { fcntl (fd, F_SETFD, FD_CLOEXEC); }
static void sock_sndbuf (int fd, int bytes) { setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof bytes); }
/* Waits up to ms for fd. Returns 1 when there is something to read (or the other side is gone), 2 when out was asked
   and the socket takes bytes again, 3 for both, 0 for neither. With no socket (fd < 0) it only waits. */
static int sock_wait (int fd, int out, int ms)
{
  struct pollfd p = { fd, POLLIN | (out ? POLLOUT : 0), 0 };
  if (poll (&p, 1, ms) <= 0) return 0;
  return ((p.revents & (POLLIN | POLLHUP | POLLERR)) ? 1 : 0) | ((p.revents & POLLOUT) ? 2 : 0);
}
static inline void sock_remove (const char *addr) { if (strncmp (addr, "tcp:", 4)) unlink (addr); }
#endif

#endif
