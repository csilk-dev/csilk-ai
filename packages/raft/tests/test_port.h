/**
 * @file test_port.h
 * @brief Cross-platform test harness adaptation layer.
 *
 * Provides thin wrappers around POSIX APIs used in the csilk-ai test suite,
 * mapping them to Win32 equivalents on Windows. On POSIX systems, the wrappers
 * are zero-overhead pass-throughs to the native APIs.
 *
 * Usage: Include this header INSTEAD of the POSIX-specific headers in test files.
 * The macros and inline functions here replace fork/exec/waitpid/kill/pipe/etc.
 *
 * @copyright MIT License
 */

#pragma once

/* ── Platform detection ───────────────────────────────────────────────── */

#if defined(_WIN32) && !defined(__CYGWIN__)
#define CSILK_TEST_WIN32 1
#else
#define CSILK_TEST_WIN32 0
#endif

/* ── Common includes ──────────────────────────────────────────────────── */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if CSILK_TEST_WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <io.h>
#  include <direct.h>
#  include <process.h>
#  include <fcntl.h>
#  include <sys/types.h>
#  include <sys/stat.h>
#else
#  include <dirent.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/wait.h>
#  include <sys/types.h>
#  include <sys/stat.h>
#  include <errno.h>
#endif

/* ── Process management ───────────────────────────────────────────────── */

#if CSILK_TEST_WIN32

/**
 * @brief Spawn a child process on Windows.
 *
 * Equivalent to fork() + execlp() on POSIX. Uses CreateProcessA to launch
 * the specified program with the given arguments. The child's stdin/stdout/stderr
 * can be redirected via the provided file descriptors (which must be Win32 HANDLEs
 * cast to int via _open_osfhandle, or -1 to inherit parent's handles).
 *
 * @param program  Path to executable (e.g., "python3" or "python").
 * @param argv     NULL-terminated argument array (argv[0] is program name).
 * @return Process ID (pseudo-PID, actually a handle index), or -1 on failure.
 */
static inline int
csilk_test_spawn(const char* program, char* const argv[])
{
    (void)program;
    /* Build command line from argv */
    char cmdline[4096] = {0};
    size_t off = 0;
    for (int i = 0; argv[i] != NULL && off < sizeof(cmdline) - 2; i++) {
        if (i > 0) cmdline[off++] = ' ';
        size_t len = strlen(argv[i]);
        if (off + len >= sizeof(cmdline) - 1) break;
        memcpy(cmdline + off, argv[i], len);
        off += len;
    }
    cmdline[off] = '\0';

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    if (!CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        return -1;
    }

    /* Close thread handle, keep process handle */
    CloseHandle(pi.hThread);

    /* Return process handle cast to int (pseudo-PID) */
    /* Note: This is a simplification. A real implementation would use a handle table. */
    /* For test purposes, we store the HANDLE in the return value. */
    return (int)(intptr_t)pi.hProcess;
}

/**
 * @brief Wait for a child process on Windows.
 *
 * @param pseudo_pid  Process handle returned by csilk_test_spawn().
 * @param status      [out] Exit status (encoded like POSIX: WEXITSTATUS extracts it).
 * @param nohang      If non-zero, return immediately if process hasn't exited.
 * @return Process ID on success, 0 if nohang and process still running, -1 on error.
 */
static inline int
csilk_test_wait(int pseudo_pid, int* status, int nohang)
{
    HANDLE hProcess = (HANDLE)(intptr_t)pseudo_pid;
    DWORD timeout = nohang ? 0 : INFINITE;
    DWORD result = WaitForSingleObject(hProcess, timeout);

    if (result == WAIT_TIMEOUT) {
        return 0; /* Still running */
    }
    if (result != WAIT_OBJECT_0) {
        return -1;
    }

    DWORD exitCode;
    if (!GetExitCodeProcess(hProcess, &exitCode)) {
        CloseHandle(hProcess);
        return -1;
    }

    if (status) {
        *status = (exitCode & 0xFF) << 8; /* Encode like POSIX WEXITSTATUS */
    }
    CloseHandle(hProcess);
    return pseudo_pid;
}

/**
 * @brief Terminate a child process on Windows.
 *
 * @param pseudo_pid  Process handle returned by csilk_test_spawn().
 * @param sig         Signal number (ignored on Windows, always terminates).
 * @return 0 on success, -1 on failure.
 */
static inline int
csilk_test_kill(int pseudo_pid, int sig)
{
    (void)sig;
    HANDLE hProcess = (HANDLE)(intptr_t)pseudo_pid;
    if (!TerminateProcess(hProcess, 1)) {
        return -1;
    }
    return 0;
}

/* POSIX compatibility macros for Windows */
/* Note: pid_t is already provided by MSYS2/MinGW <sys/types.h> */
#define WNOHANG 1
#define WIFEXITED(status) (((status) & 0x7F) == 0)
#define WEXITSTATUS(status) (((status) >> 8) & 0xFF)

/* Use csilk_test_* functions as replacements */
#define fork() (errno = ENOSYS, -1) /* Force compile errors if used directly */
#define waitpid(pid, status, options) csilk_test_wait(pid, status, (options) & WNOHANG)
#define kill(pid, sig) csilk_test_kill(pid, sig)

#else /* POSIX */

/* On POSIX, just use the native APIs */
static inline int
csilk_test_spawn(const char* program, char* const argv[])
{
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        /* Child */
        execvp(program, argv);
        _exit(127);
    }
    return (int)pid;
}

static inline int
csilk_test_wait(int pid, int* status, int nohang)
{
    int options = nohang ? WNOHANG : 0;
    pid_t result = waitpid((pid_t)pid, status, options);
    return (int)result;
}

static inline int
csilk_test_kill(int pid, int sig)
{
    return kill((pid_t)pid, sig);
}

#endif /* CSILK_TEST_WIN32 */

/* ── Pipes and file descriptors ───────────────────────────────────────── */

#if CSILK_TEST_WIN32

/**
 * @brief Create a pipe on Windows.
 *
 * Returns two file descriptors: pipefd[0] is read end, pipefd[1] is write end.
 * Uses _pipe() from MSVCRT.
 */
static inline int
csilk_test_pipe(int pipefd[2])
{
    return _pipe(pipefd, 65536, _O_BINARY);
}

/**
 * @brief Duplicate a file descriptor on Windows.
 */
static inline int
csilk_test_dup2(int oldfd, int newfd)
{
    return _dup2(oldfd, newfd);
}

/**
 * @brief Close a file descriptor on Windows.
 */
static inline int
csilk_test_close(int fd)
{
    return _close(fd);
}

/**
 * @brief Read from a file descriptor on Windows.
 */
static inline ssize_t
csilk_test_read(int fd, void* buf, size_t count)
{
    return _read(fd, buf, (unsigned int)count);
}

/**
 * @brief Write to a file descriptor on Windows.
 */
static inline ssize_t
csilk_test_write(int fd, const void* buf, size_t count)
{
    return _write(fd, buf, (unsigned int)count);
}

/* Standard file descriptor numbers */
#ifndef STDIN_FILENO
#define STDIN_FILENO  _fileno(stdin)
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO _fileno(stdout)
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO _fileno(stderr)
#endif

/* /dev/null equivalent */
#define CSILK_TEST_DEV_NULL "NUL"

#else /* POSIX */

static inline int csilk_test_pipe(int pipefd[2]) { return pipe(pipefd); }
static inline int csilk_test_dup2(int oldfd, int newfd) { return dup2(oldfd, newfd); }
static inline int csilk_test_close(int fd) { return close(fd); }
static inline ssize_t csilk_test_read(int fd, void* buf, size_t count) { return read(fd, buf, count); }
static inline ssize_t csilk_test_write(int fd, const void* buf, size_t count) { return write(fd, buf, count); }

#define CSILK_TEST_DEV_NULL "/dev/null"

#endif /* CSILK_TEST_WIN32 */

/* ── Temporary files and directories ──────────────────────────────────── */

#if CSILK_TEST_WIN32

/**
 * @brief Create a temporary directory on Windows.
 *
 * Modifies tmpl in place (replaces trailing XXXXXX). Returns tmpl on success,
 * NULL on failure.
 */
static inline char*
csilk_test_mkdtemp(char* tmpl)
{
    /* Simple implementation: use _mktemp_s + _mkdir */
    if (_mktemp_s(tmpl, strlen(tmpl) + 1) != 0) {
        return NULL;
    }
    if (_mkdir(tmpl) != 0) {
        return NULL;
    }
    return tmpl;
}

/**
 * @brief Create a temporary file on Windows.
 *
 * Modifies tmpl in place. Returns file descriptor on success, -1 on failure.
 */
static inline int
csilk_test_mkstemp(char* tmpl)
{
    if (_mktemp_s(tmpl, strlen(tmpl) + 1) != 0) {
        return -1;
    }
    return _open(tmpl, _O_CREAT | _O_EXCL | _O_RDWR, _S_IREAD | _S_IWRITE);
}

/**
 * @brief Delete a file on Windows.
 */
static inline int
csilk_test_unlink(const char* path)
{
    return _unlink(path);
}

/**
 * @brief Remove a directory on Windows.
 */
static inline int
csilk_test_rmdir(const char* path)
{
    return _rmdir(path);
}

/**
 * @brief Check file accessibility on Windows.
 */
static inline int
csilk_test_access(const char* path, int mode)
{
    return _access(path, mode);
}

#ifndef R_OK
#define R_OK 4
#endif

#else /* POSIX */

static inline char* csilk_test_mkdtemp(char* tmpl) { return mkdtemp(tmpl); }
static inline int csilk_test_mkstemp(char* tmpl) { return mkstemp(tmpl); }
static inline int csilk_test_unlink(const char* path) { return unlink(path); }
static inline int csilk_test_rmdir(const char* path) { return rmdir(path); }
static inline int csilk_test_access(const char* path, int mode) { return access(path, mode); }

#endif /* CSILK_TEST_WIN32 */

/**
 * @brief Create a unique temporary directory under the platform temp dir.
 */
static inline char*
csilk_test_mkdtemp_prefix(char* out, size_t cap, const char* prefix)
{
    if (!out || cap == 0 || !prefix) {
        return NULL;
    }
#if CSILK_TEST_WIN32
    char base[MAX_PATH];
    DWORD n = GetTempPathA((DWORD)sizeof(base), base);
    if (n == 0 || n >= sizeof(base)) {
        snprintf(base, sizeof(base), ".");
    }
    size_t len = strlen(base);
    size_t min_len = 1;
    if (len >= 2 &&
        ((base[0] >= 'A' && base[0] <= 'Z') || (base[0] >= 'a' && base[0] <= 'z')) &&
        base[1] == ':') {
        min_len = 2;
    }
    while (len > min_len && (base[len - 1] == '\\' || base[len - 1] == '/')) {
        base[--len] = '\0';
    }
    int w = snprintf(out, cap, "%s\\%s_XXXXXX", base, prefix);
#else
    const char* tmpdir = getenv("TMPDIR");
    if (!tmpdir || !tmpdir[0]) {
        tmpdir = "/tmp";
    }
    char base[512];
    int  bw = snprintf(base, sizeof(base), "%s", tmpdir);
    if (bw < 0 || (size_t)bw >= sizeof(base)) {
        return NULL;
    }
    size_t len = strlen(base);
    while (len > 1 && base[len - 1] == '/') {
        base[--len] = '\0';
    }
    int w = snprintf(out, cap, "%s/%s_XXXXXX", base, prefix);
#endif
    if (w < 0 || (size_t)w >= cap) {
        return NULL;
    }
    return csilk_test_mkdtemp(out);
}

/**
 * @brief Recursively remove a directory tree (best-effort test cleanup).
 */
static inline void
csilk_test_rm_rf(const char* path)
{
    if (!path || !path[0]) {
        return;
    }
#if CSILK_TEST_WIN32
    char pattern[MAX_PATH * 2];
    int  pw = snprintf(pattern, sizeof(pattern), "%s\\*", path);
    if (pw < 0 || (size_t)pw >= sizeof(pattern)) {
        return;
    }
    WIN32_FIND_DATAA fd;
    HANDLE           h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) {
                continue;
            }
            char child[MAX_PATH * 2];
            int  cw = snprintf(child, sizeof(child), "%s\\%s", path, fd.cFileName);
            if (cw < 0 || (size_t)cw >= sizeof(child)) {
                continue;
            }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                csilk_test_rm_rf(child);
            } else {
                DeleteFileA(child);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
#else
    DIR* d = opendir(path);
    if (d) {
        struct dirent* ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }
            char child[1024];
            int  cw = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
            if (cw < 0 || (size_t)cw >= sizeof(child)) {
                continue;
            }
            struct stat st;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
                csilk_test_rm_rf(child);
            } else {
                unlink(child);
            }
        }
        closedir(d);
    }
    rmdir(path);
#endif
}

/* ── Sleep functions ──────────────────────────────────────────────────── */

#if CSILK_TEST_WIN32

/**
 * @brief Sleep for microseconds on Windows.
 *
 * Converts to milliseconds and uses Sleep().
 */
static inline void
csilk_test_usleep(unsigned int usec)
{
    Sleep(usec / 1000);
}

#else /* POSIX */

static inline void csilk_test_usleep(unsigned int usec) { usleep(usec); }

#endif /* CSILK_TEST_WIN32 */

/* ── Sockets (minimal abstraction for test_http_loopback.h) ───────────── */

#if CSILK_TEST_WIN32

/* Winsock2 initialization */
static inline int
csilk_test_socket_init(void)
{
    WSADATA wsaData;
    return WSAStartup(MAKEWORD(2, 2), &wsaData);
}

static inline void
csilk_test_socket_cleanup(void)
{
    WSACleanup();
}

#define csilk_test_close_socket(fd) closesocket(fd)

#else /* POSIX */

static inline int csilk_test_socket_init(void) { return 0; }
static inline void csilk_test_socket_cleanup(void) {}
#define csilk_test_close_socket(fd) close(fd)

#endif /* CSILK_TEST_WIN32 */
