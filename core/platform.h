/*
 * Platform abstraction for freeline's C core.
 *
 * freeline uses four things that differ between POSIX and Windows:
 *   1. file locking: flock() ↔ LockFileEx()
 *   2. memory mapping: mmap() ↔ CreateFileMapping() + MapViewOfFile()
 *   3. UTC time breakdown: gmtime_r() ↔ gmtime_s()
 *   4. 64-bit multiply/divide with 128-bit intermediate
 *
 * This header exposes a thin POSIX-shaped API that both platforms implement.
 * freeline.c should not contain any #ifdef _WIN32 — it all lives here.
 */

#ifndef FREELINE_PLATFORM_H
#define FREELINE_PLATFORM_H

/* Must come before any system header. Enables clock_gettime, flock, gmtime_r. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <string.h>

#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <intrin.h>

/* On Windows a "file descriptor" from _open() is an int, but we need the
 * underlying HANDLE for LockFileEx/CreateFileMapping. Our fl_file_t carries
 * both so the rest of the code can keep using a single handle value. */
typedef struct {
    int    fd;      /* CRT-level fd (from _open) */
    HANDLE h;       /* Win32 handle (_get_osfhandle) */
} fl_file_t;

/* Brace-only form so this works as a static initializer under -Wpedantic.
 * (Compound literals at file scope are legal C99+ but some toolchains warn.) */
#define FL_INVALID_FILE { -1, INVALID_HANDLE_VALUE }

static inline int fl_file_valid(fl_file_t f) { return f.fd >= 0; }

static inline fl_file_t
fl_open_rw(const char *path)
{
    fl_file_t f = FL_INVALID_FILE;
    f.fd = _open(path, _O_RDWR | _O_CREAT | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (f.fd < 0) return (fl_file_t)FL_INVALID_FILE;
    f.h = (HANDLE)_get_osfhandle(f.fd);
    return f;
}

static inline void
fl_close(fl_file_t f)
{
    if (f.fd >= 0) _close(f.fd);
}

static inline int
fl_size(fl_file_t f, uint64_t *out)
{
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f.h, &sz)) return -1;
    *out = (uint64_t)sz.QuadPart;
    return 0;
}

static inline int
fl_truncate(fl_file_t f, uint64_t size)
{
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)size;
    if (!SetFilePointerEx(f.h, li, NULL, FILE_BEGIN)) return -1;
    if (!SetEndOfFile(f.h)) return -1;
    return 0;
}

/* Exclusive whole-file lock; blocks until acquired. */
static inline int
fl_lock(fl_file_t f)
{
    OVERLAPPED ov = {0};
    if (!LockFileEx(f.h, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov))
        return -1;
    return 0;
}

static inline void
fl_unlock(fl_file_t f)
{
    OVERLAPPED ov = {0};
    (void)UnlockFileEx(f.h, 0, MAXDWORD, MAXDWORD, &ov);
}

/* Map the first `size` bytes of f as shared RW. Returns NULL on failure. */
static inline void *
fl_mmap(fl_file_t f, size_t size)
{
    HANDLE m = CreateFileMappingA(f.h, NULL, PAGE_READWRITE, 0, (DWORD)size, NULL);
    if (!m) return NULL;
    void *addr = MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, size);
    /* It's OK to close the mapping handle after mapping; the view stays valid. */
    CloseHandle(m);
    return addr;
}

static inline void
fl_munmap(void *addr, size_t size)
{
    (void)size;
    if (addr) UnmapViewOfFile(addr);
}

/* Windows uses gmtime_s with (tm*, time_t*) order (opposite of POSIX). */
static inline void
fl_gmtime(time_t t, struct tm *out)
{
    gmtime_s(out, &t);
}

#else  /* POSIX */

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

typedef struct { int fd; } fl_file_t;

#define FL_INVALID_FILE { -1 }

static inline int fl_file_valid(fl_file_t f) { return f.fd >= 0; }

static inline fl_file_t
fl_open_rw(const char *path)
{
    fl_file_t f;
    f.fd = open(path, O_RDWR | O_CREAT, 0600);
    return f;
}

static inline void
fl_close(fl_file_t f)
{
    if (f.fd >= 0) close(f.fd);
}

static inline int
fl_size(fl_file_t f, uint64_t *out)
{
    struct stat st;
    if (fstat(f.fd, &st) < 0) return -1;
    *out = (uint64_t)st.st_size;
    return 0;
}

static inline int
fl_truncate(fl_file_t f, uint64_t size)
{
    return ftruncate(f.fd, (off_t)size);
}

static inline int
fl_lock(fl_file_t f)
{
    while (flock(f.fd, LOCK_EX) < 0) {
        if (errno != EINTR) return -1;
    }
    return 0;
}

static inline void
fl_unlock(fl_file_t f)
{
    (void)flock(f.fd, LOCK_UN);
}

static inline void *
fl_mmap(fl_file_t f, size_t size)
{
    void *addr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, f.fd, 0);
    return (addr == MAP_FAILED) ? NULL : addr;
}

static inline void
fl_munmap(void *addr, size_t size)
{
    if (addr) munmap(addr, size);
}

static inline void
fl_gmtime(time_t t, struct tm *out)
{
    gmtime_r(&t, out);
}

#endif  /* platform */

/* ---- 64-bit mul/div with 128-bit intermediate, portable. ----
 * Used for refill math: added = (elapsed * cap) / period. */

#if defined(__SIZEOF_INT128__)

static inline uint64_t
fl_muldiv64(uint64_t a, uint64_t b, uint64_t c)
{
    if (c == 0) return 0;
    return (uint64_t)(((__uint128_t)a * (__uint128_t)b) / (__uint128_t)c);
}

#elif defined(_MSC_VER) && defined(_M_X64)

/* _umul128 + _udiv128 are MSVC x64 intrinsics (VS 2019+). */
static inline uint64_t
fl_muldiv64(uint64_t a, uint64_t b, uint64_t c)
{
    if (c == 0) return 0;
    uint64_t hi, lo = _umul128(a, b, &hi);
    uint64_t rem;
    /* _udiv128 traps on overflow (quotient > UINT64_MAX). Saturate instead. */
    if (hi >= c) return UINT64_MAX;
    return _udiv128(hi, lo, c, &rem);
}

#else

/* Portable fallback: split into 32-bit halves. Slower, but works anywhere. */
static inline uint64_t
fl_muldiv64(uint64_t a, uint64_t b, uint64_t c)
{
    if (c == 0) return 0;
    /* Compute a*b as 128 bits using 32x32=64 multiplies. */
    uint64_t a_lo = (uint32_t)a, a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b, b_hi = b >> 32;
    uint64_t ll = a_lo * b_lo;
    uint64_t lh = a_lo * b_hi;
    uint64_t hl = a_hi * b_lo;
    uint64_t hh = a_hi * b_hi;
    uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;
    uint64_t lo  = (ll & 0xFFFFFFFFULL) | (mid << 32);
    uint64_t hi  = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
    if (hi >= c) return UINT64_MAX;
    /* Long division: 128/64 → 64. Shift-subtract, 128 iterations. */
    uint64_t q = 0, r = hi;
    for (int i = 0; i < 64; i++) {
        uint64_t new_r = (r << 1) | (lo >> 63);
        lo <<= 1;
        q <<= 1;
        if (new_r >= c) {
            new_r -= c;
            q |= 1;
        }
        r = new_r;
    }
    return q;
}

#endif

#endif /* FREELINE_PLATFORM_H */
