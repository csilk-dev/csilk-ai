/**
 * @file wal_port.h
 * @brief Cross-platform I/O shims for the WAL layer.
 *
 * The WAL layer uses a handful of POSIX primitives that do not exist on
 * Windows (UCRT/MinGW in particular lacks iovec/writev/fdatasync/fsync).
 * This header provides:
 *   - a portable `struct iovec` (system definition when available),
 *   - `CSILK_WAL_HAVE_NATIVE_WRITEV` so wal.c can pick between a native
 *     writev() loop and a per-iov write() emulation,
 *   - `CSILK_WAL_SYNC_FD(fd)` / `CSILK_WAL_SYNC_DIR(fd)` durability
 *     primitives (fdatasync on Linux, fsync on macOS, FlushFileBuffers on
 *     Windows, no-op for directories on Windows).
 *
 * the csilk-workflow package keeps an identical copy under its own src/common/
 * so that each package stays build-standalone.
 *
 * @copyright MIT License
 */
#ifndef CSILK_RAFT_WAL_PORT_H
#define CSILK_RAFT_WAL_PORT_H

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

#ifdef O_BINARY
#define CSILK_WAL_O_BINARY O_BINARY
#else
#define CSILK_WAL_O_BINARY 0
#endif

#if defined(_WIN32) && !defined(__CYGWIN__)

/* ── Windows / UCRT (MinGW & MSVC): emulate the missing primitives ───── */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <direct.h>
#include <io.h>
#include <windows.h>

#ifndef CSILK_WAL_IOVEC_DEFINED
struct iovec {
    void*  iov_base;
    size_t iov_len;
};
#define CSILK_WAL_IOVEC_DEFINED
#endif

#define CSILK_WAL_HAVE_NATIVE_WRITEV 0

/* File-data durability: FlushFileBuffers() forces cached data to disk. */
static inline int
csilk_wal_sync_fd(int fd)
{
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE || h == NULL) {
        return -1;
    }
    return FlushFileBuffers(h) ? 0 : -1;
}

/* Directory fsync has no Windows equivalent (NTFS does not persist
 * directory entries on a per-handle basis); best-effort no-op. */
#define CSILK_WAL_SYNC_DIR(fd) (0)

/* The 2-arg POSIX mkdir(dir, mode) does not exist on Windows. */
#define csilk_wal_mkdir2(path) _mkdir((path))

#else /* POSIX (Linux / macOS / MinGW-GNU) */

#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define CSILK_WAL_HAVE_NATIVE_WRITEV 1

#if defined(__linux__)
static inline int
csilk_wal_sync_fd(int fd)
{
    int rc;
    do {
        rc = fdatasync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}
#else
static inline int
csilk_wal_sync_fd(int fd)
{
    int rc;
    do {
        rc = fsync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}
#endif

#define csilk_wal_mkdir2(path) mkdir((path), 0755)

#endif /* _WIN32 */

#endif /* CSILK_RAFT_WAL_PORT_H */
