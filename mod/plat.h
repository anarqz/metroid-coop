/* plat.h - the few OS calls the co-op mod makes, for Windows and Linux. GPL-3.0-or-later.
   Windows: the Win32 headers as they are. Linux: the same names (the subset the mod uses) on POSIX, so the sources
   stay one. Linux builds: tools/build_mod_linux.sh (gcc, -shared -fPIC). */
#ifndef COOP_PLAT_H
#define COOP_PLAT_H

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <string.h>
#define PLAT_EXPORT __declspec(dllexport)
#define PLAT_SEP '\\'
#define PLAT_LIB ".dll"
static inline int plat_window_focused(void) {   /* this game's window is the one in front */
    HWND fg = GetForegroundWindow(); DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
/* this machine's IPv4 addresses (network order), up to max: the host name's addresses (sockets started) */
static inline int plat_ifaddrs(uint32_t* out, int max) {
    char h[256]; int n = 0; struct addrinfo hint, *r, *p;
    if (gethostname(h, sizeof h)) return 0;
    memset(&hint, 0, sizeof hint); hint.ai_family = AF_INET; hint.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(h, 0, &hint, &r)) return 0;
    for (p = r; p && n < max; p = p->ai_next) out[n++] = ((struct sockaddr_in*)p->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(r); return n;
}
static inline void* plat_dlopen(const char* p) { return (void*)LoadLibraryA(p); }
static inline void* plat_dlsym(void* h, const char* n) { return (void*)GetProcAddress((HMODULE)h, n); }
static inline void plat_dlclose(void* h) { FreeLibrary((HMODULE)h); }

#else /* ---------------------------------------------------------------- Linux (POSIX) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* process_vm_readv */
#endif
#include <sys/uio.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <fnmatch.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <ifaddrs.h>
#include <net/if.h>

#define PLAT_EXPORT __attribute__((visibility("default")))
#define PLAT_SEP '/'
#define PLAT_LIB ".so"

typedef uint32_t DWORD;
typedef int32_t LONG;
typedef int BOOL;
typedef void* HANDLE;
typedef unsigned long u_long;
#ifndef MAX_PATH
#define MAX_PATH 1024
#endif
#define TRUE 1
#define FALSE 0

/* time */
static inline DWORD GetTickCount(void) {   /* ms since boot, wraps at 32 bits like Windows */
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (DWORD)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u);
}
typedef struct { uint16_t wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;
static inline void GetLocalTime(SYSTEMTIME* s) {
    struct timeval tv; gettimeofday(&tv, 0); struct tm t; time_t sec = tv.tv_sec; localtime_r(&sec, &t);
    s->wYear = (uint16_t)(t.tm_year + 1900); s->wMonth = (uint16_t)(t.tm_mon + 1); s->wDayOfWeek = (uint16_t)t.tm_wday;
    s->wDay = (uint16_t)t.tm_mday; s->wHour = (uint16_t)t.tm_hour; s->wMinute = (uint16_t)t.tm_min; s->wSecond = (uint16_t)t.tm_sec;
    s->wMilliseconds = (uint16_t)(tv.tv_usec / 1000);
}

/* atomics and locks */
static inline LONG InterlockedExchange(volatile LONG* p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
typedef pthread_rwlock_t SRWLOCK;
#define SRWLOCK_INIT PTHREAD_RWLOCK_INITIALIZER
#define AcquireSRWLockExclusive(l) pthread_rwlock_wrlock(l)
#define ReleaseSRWLockExclusive(l) pthread_rwlock_unlock(l)
#define AcquireSRWLockShared(l)    pthread_rwlock_rdlock(l)
#define ReleaseSRWLockShared(l)    pthread_rwlock_unlock(l)

/* memory: 1 when [p, p+n) cannot be read (a copy through the kernel fails with EFAULT instead of faulting here) */
typedef uintptr_t UINT_PTR;
static inline int IsBadReadPtr(const void* p, UINT_PTR n) {
    char buf[4096]; const char* a = (const char*)p;
    while (n) {
        size_t k = n < sizeof buf ? (size_t)n : sizeof buf;
        struct iovec lo = { buf, k }, re = { (void*)a, k };
        if (process_vm_readv(getpid(), &lo, 1, &re, 1, 0) != (ssize_t)k) return 1;
        a += k; n -= k;
    }
    return 0;
}

/* process */
static inline DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }
static inline DWORD GetLastError(void) { return (DWORD)errno; }
#define ERROR_ALREADY_EXISTS EEXIST
static inline DWORD GetModuleFileNameA(void* mod, char* out, DWORD n) {   /* only mod = 0: the game's executable */
    (void)mod; ssize_t k = readlink("/proc/self/exe", out, n ? n - 1 : 0);
    if (k < 0) k = 0;
    out[k] = 0; return (DWORD)k;
}
static inline int plat_ifaddrs(uint32_t* out, int max) {   /* the IPv4 addresses of the interfaces that are up */
    struct ifaddrs *l, *i; int n = 0;
    if (getifaddrs(&l)) return 0;
    for (i = l; i && n < max; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP)) out[n++] = ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr;
    freeifaddrs(l); return n;
}
static inline int plat_window_focused(void) { return 1; }   /* replaced by the runtime's answer when it has one (coop_input) */
static inline void* plat_dlopen(const char* p) { return dlopen(p, RTLD_NOW | RTLD_LOCAL); }
static inline void* plat_dlsym(void* h, const char* n) { return dlsym(h, n); }
static inline void plat_dlclose(void* h) { dlclose(h); }

/* files */
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_NORMAL 0x80u
typedef struct { DWORD dwLowDateTime, dwHighDateTime; } FILETIME;
typedef struct { DWORD dwFileAttributes; FILETIME ftLastWriteTime; DWORD nFileSizeHigh, nFileSizeLow; } WIN32_FILE_ATTRIBUTE_DATA;
enum { GetFileExInfoStandard = 0 };
static inline DWORD GetFileAttributesA(const char* p) {
    struct stat st; if (stat(p, &st)) return INVALID_FILE_ATTRIBUTES;
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
static inline BOOL GetFileAttributesExA(const char* p, int lvl, WIN32_FILE_ATTRIBUTE_DATA* d) {
    (void)lvl; struct stat st; if (stat(p, &st)) return FALSE;
    uint64_t t = (uint64_t)st.st_mtim.tv_sec * 10000000ull + (uint64_t)st.st_mtim.tv_nsec / 100u;   /* 100 ns units */
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    d->ftLastWriteTime.dwLowDateTime = (DWORD)t; d->ftLastWriteTime.dwHighDateTime = (DWORD)(t >> 32);
    d->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32); d->nFileSizeLow = (DWORD)st.st_size;
    return TRUE;
}
static inline LONG CompareFileTime(const FILETIME* a, const FILETIME* b) {
    uint64_t x = (uint64_t)a->dwHighDateTime << 32 | a->dwLowDateTime, y = (uint64_t)b->dwHighDateTime << 32 | b->dwLowDateTime;
    return x < y ? -1 : x > y;
}
static inline BOOL DeleteFileA(const char* p) { return unlink(p) == 0; }
static inline BOOL CreateDirectoryA(const char* p, void* sec) { (void)sec; return mkdir(p, 0755) == 0; }
static inline BOOL RemoveDirectoryA(const char* p) { return rmdir(p) == 0; }
static inline BOOL MoveFileA(const char* from, const char* to) {   /* Windows: fails when <to> exists */
    struct stat st; if (!stat(to, &st)) { errno = EEXIST; return FALSE; }
    return rename(from, to) == 0;
}
#define MOVEFILE_REPLACE_EXISTING 1u
static inline BOOL MoveFileExA(const char* from, const char* to, DWORD fl) { (void)fl; return rename(from, to) == 0; }
static inline BOOL CopyFileA(const char* from, const char* to, BOOL fail_if_exists) {
    struct stat st; if (fail_if_exists && !stat(to, &st)) return FALSE;
    FILE* a = fopen(from, "rb"); if (!a) return FALSE;
    FILE* b = fopen(to, "wb"); if (!b) { fclose(a); return FALSE; }
    char buf[65536]; size_t n; int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, a)) > 0) if (fwrite(buf, 1, n, b) != n) { ok = 0; break; }
    fclose(a); if (fclose(b)) ok = 0;
    return ok;
}
/* FindFirstFileA / FindNextFileA: a "dir/pattern" with * and ? in the last part only */
typedef struct { DWORD dwFileAttributes; char cFileName[260]; } WIN32_FIND_DATAA;
typedef struct { DIR* d; char dir[MAX_PATH]; char pat[260]; } PlatFind;
#define INVALID_HANDLE_VALUE ((HANDLE)0)
static inline BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA* fd) {
    PlatFind* f = (PlatFind*)h; struct dirent* e;
    while ((e = readdir(f->d))) {
        if (fnmatch(f->pat, e->d_name, 0)) continue;
        snprintf(fd->cFileName, sizeof fd->cFileName, "%s", e->d_name);
        char full[MAX_PATH + 260]; snprintf(full, sizeof full, "%s%s", f->dir, e->d_name);
        DWORD at = GetFileAttributesA(full); fd->dwFileAttributes = at == INVALID_FILE_ATTRIBUTES ? 0 : at;
        return TRUE;
    }
    return FALSE;
}
static inline BOOL FindClose(HANDLE h) { PlatFind* f = (PlatFind*)h; if (!f) return FALSE; closedir(f->d); free(f); return TRUE; }
static inline HANDLE FindFirstFileA(const char* path, WIN32_FIND_DATAA* fd) {
    PlatFind* f = (PlatFind*)calloc(1, sizeof *f); if (!f) return INVALID_HANDLE_VALUE;
    const char* sl = strrchr(path, '/');
    if (sl) { size_t n = (size_t)(sl - path) + 1; if (n >= sizeof f->dir) n = sizeof f->dir - 1; memcpy(f->dir, path, n); f->dir[n] = 0; }
    else strcpy(f->dir, "./");
    snprintf(f->pat, sizeof f->pat, "%s", sl ? sl + 1 : path);
    f->d = opendir(f->dir);
    if (!f->d) { free(f); return INVALID_HANDLE_VALUE; }
    if (!FindNextFileA(f, fd)) { FindClose(f); return INVALID_HANDLE_VALUE; }
    return f;
}

/* sockets (winsock names) */
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define closesocket close
typedef struct { int unused; } WSADATA;
#define MAKEWORD(a, b) ((uint16_t)(((uint8_t)(a)) | ((uint16_t)((uint8_t)(b))) << 8))
static inline int WSAStartup(uint16_t v, WSADATA* w) { (void)v; (void)w; return 0; }
static inline int WSAGetLastError(void) { return errno; }
static inline int ioctlsocket(SOCKET s, long cmd, u_long* arg) {   /* only FIONBIO */
    (void)cmd; int fl = fcntl(s, F_GETFL, 0); if (fl < 0) return -1;
    return fcntl(s, F_SETFL, *arg ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
}
#endif
#endif
