/**
 * @file raft_port.h
 * @brief Cross-platform socket/durability shims for the Raft transport layer.
 *
 * Windows (UCRT/MinGW) lacks poll(), fcntl(), O_NONBLOCK and provides
 * socket/file durability through Win32 instead of POSIX. This header wraps
 * those differences behind static inline helpers so raft_transport.c stays
 * platform-agnostic.
 *
 * @copyright MIT License
 */
#ifndef CSILK_RAFT_PORT_H
#define CSILK_RAFT_PORT_H

#include <errno.h>
#include <sys/types.h>

#if defined(_WIN32) && !defined(__CYGWIN__)

/* ── Windows / UCRT ─────────────────────────────────────────────────── */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

static int _raft_wsa_refcount = 0;

static inline int
csilk_raft_wsa_init(void)
{
    if (_raft_wsa_refcount++ == 0) {
        WSADATA wsa;
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0 ? 0 : -1;
    }
    return 0;
}

static inline void
csilk_raft_wsa_cleanup(void)
{
    if (_raft_wsa_refcount > 0 && --_raft_wsa_refcount == 0) {
        WSACleanup();
    }
}

static inline void
csilk_raft_close_socket(int fd)
{
    closesocket(fd);
}

static inline void
csilk_raft_set_nonblocking(int fd)
{
    u_long v = 1;
    ioctlsocket(fd, FIONBIO, &v);
}

static inline int
csilk_raft_poll_one(int fd, int timeout_ms)
{
    fd_set         rf;
    struct timeval tv;
    FD_ZERO(&rf);
    FD_SET(fd, &rf);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select((int)fd + 1, &rf, NULL, NULL, &tv);
}

static inline int
csilk_raft_err_recoverable(void)
{
    int e = WSAGetLastError();
    return e == WSAEINTR || e == WSAEWOULDBLOCK || e == WSAECONNRESET;
}

static inline void
csilk_raft_msleep(int ms)
{
    Sleep((DWORD)ms);
}

static inline int
csilk_raft_set_reuseaddr(int fd)
{
    int opt = 1;
    /* Winsock's setsockopt takes a const char* (not const void*). */
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
}

#else /* POSIX: Linux / macOS / MinGW-GNU */

/* ── POSIX ──────────────────────────────────────────────────────────── */
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>

static inline int
csilk_raft_wsa_init(void)
{
    return 0;
}

static inline void
csilk_raft_wsa_cleanup(void)
{
}

static inline void
csilk_raft_close_socket(int fd)
{
    close(fd);
}

static inline void
csilk_raft_set_nonblocking(int fd)
{
    int f = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, f | O_NONBLOCK);
}

static inline int
csilk_raft_poll_one(int fd, int timeout_ms)
{
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    return poll(&p, 1, timeout_ms);
}

static inline int
csilk_raft_err_recoverable(void)
{
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
}

static inline void
csilk_raft_msleep(int ms)
{
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&req, NULL);
}

static inline int
csilk_raft_set_reuseaddr(int fd)
{
    int opt = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
}

#endif /* _WIN32 */

#endif /* CSILK_RAFT_PORT_H */
