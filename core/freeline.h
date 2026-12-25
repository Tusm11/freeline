/*
 * freeline - free-tier API quota gateway
 *
 * Core quota engine. The entire state fits in a single mmap'd file so:
 *   - Python side can read without a running daemon ('freeline status' works
 *     even if the proxy is off)
 *   - Quota survives crashes and restarts
 *   - No DB dependency; one file, one header, done
 *
 * Design choice: token bucket per window, not sliding log.
 * - Token bucket is O(1) space + time, trivial to persist.
 * - Slightly stricter than a true rolling window (good: we'd rather
 *   refuse than 429), and the 429-feedback loop corrects drift from reality.
 *
 * All times are nanoseconds since the Unix epoch (monotonic wall clock).
 * All token counts are fixed-point x1000 so refill math stays integer
 * even for fractional rates (e.g. 10 req/60s = 166 micro-tokens/ms).
 */

#ifndef FREELINE_H
#define FREELINE_H

#include <stdint.h>
#include <stddef.h>

/* DLL export/import glue.
 *   - Windows DLLs export nothing by default; functions meant to be callable
 *     from outside the DLL must be marked __declspec(dllexport) when BUILDING
 *     the DLL, and __declspec(dllimport) when CONSUMING it from C/C++ code.
 *   - Define FREELINE_BUILDING_DLL in the build system when compiling the DLL.
 *   - Consumers that use ctypes/cffi don't see this header, so dllimport only
 *     matters for C/C++ clients that #include freeline.h. */
#if defined(_WIN32)
#  if defined(FREELINE_BUILDING_DLL)
#    define FREELINE_API __declspec(dllexport)
#  else
#    define FREELINE_API __declspec(dllimport)
#  endif
#else
#  define FREELINE_API __attribute__((visibility("default")))
#endif

#define FREELINE_MAGIC        0x45455246u  /* 'FREE' little-endian */
#define FREELINE_VERSION      1
#define FREELINE_MAX_PROVIDERS   64
#define FREELINE_MAX_KEYS        8    /* per provider */
#define FREELINE_NAME_LEN        32

/* Each limit window is one of these. A provider key has several
 * (RPM, RPD, TPM, monthly). Unused windows have cap = 0 and are skipped.
 *
 * Raw-integer tokens, no scaling. Refill computed on demand as
 *   added = (elapsed_ns * cap) / period_ns
 * using 128-bit intermediate to avoid overflow for long idle + large cap. */
typedef struct {
    uint64_t cap;              /* max tokens. 0 = window unused. */
    uint64_t tokens;           /* current tokens available. */
    uint64_t period_ns;        /* window length (e.g. 60e9 for a minute). */
    uint64_t last_refill_ns;   /* when we last refilled. */
} freeline_window_t;

typedef enum {
    FREELINE_W_RPM = 0,    /* requests per minute */
    FREELINE_W_RPD = 1,    /* requests per day */
    FREELINE_W_TPM = 2,    /* tokens per minute */
    FREELINE_W_MONTH = 3,  /* tokens per calendar month */
    FREELINE_W_COUNT = 4
} freeline_window_kind_t;

typedef struct {
    char     label[FREELINE_NAME_LEN];     /* user-supplied name e.g. "groq-main" */
    uint8_t  key_hash[16];               /* first 16 bytes of SHA-256(key) for display */
    uint8_t  active;                     /* 0 = disabled (user or auto) */
    uint8_t  _pad[7];

    freeline_window_t windows[FREELINE_W_COUNT];

    uint32_t in_flight;                  /* concurrent requests in progress */
    uint32_t concurrent_cap;             /* 0 = no concurrent limit */

    /* Observed-reality feedback: 429s make us stricter, successes relax. */
    uint64_t disabled_until_ns;          /* backoff from last 429 */
    uint64_t total_requests;             /* lifetime counter */
    uint64_t total_429s;                 /* lifetime 429s observed */
    uint64_t last_used_ns;
} freeline_key_state_t;

typedef struct {
    char     name[FREELINE_NAME_LEN];      /* "groq", "gemini-free", "openrouter-free" */
    uint32_t num_keys;
    uint32_t equiv_class;                /* providers with same class are interchangeable */
    freeline_key_state_t keys[FREELINE_MAX_KEYS];
} freeline_provider_t;

/* Top of the mmap file. Fixed-size, no pointers, no allocations.
 * Growing to more providers means bumping FREELINE_MAX_PROVIDERS and
 * re-creating the file (freeline will migrate; state is derivative). */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t num_providers;
    uint32_t _reserved;
    uint64_t created_ns;
    uint64_t updated_ns;
    freeline_provider_t providers[FREELINE_MAX_PROVIDERS];
} freeline_state_t;

/* --- API --- */

/* Result of a pre-flight check. */
typedef enum {
    FREELINE_OK = 0,            /* proceed, key index set */
    FREELINE_WAIT = 1,          /* queue; retry_after_ns set */
    FREELINE_DENIED = 2,        /* no key in this equiv class has budget */
    FREELINE_NO_PROVIDER = 3,   /* unknown provider name */
    FREELINE_IO = 4             /* file/mmap error */
} freeline_result_t;

typedef struct {
    freeline_result_t status;
    uint32_t provider_idx;
    uint32_t key_idx;
    uint64_t retry_after_ns;  /* set when status == WAIT */
    char     reason[64];      /* human-readable, for status/tail */
} freeline_decision_t;

/* Open or create the state file. Returns 0 on success. */
FREELINE_API int freeline_open(const char *path);
FREELINE_API void freeline_close(void);

/* Pick a key for this request. equiv_class_or_provider is either
 * the provider name (pinned routing) or "class:chat-fast" style selector.
 * token_cost is the estimated token count for TPM/monthly accounting;
 * use 1 for pure RPM/RPD providers. */
FREELINE_API freeline_decision_t freeline_check(const char *selector, uint64_t token_cost);

/* Call AFTER the request returns, to update state with reality. */
FREELINE_API void freeline_commit(uint32_t provider_idx, uint32_t key_idx,
                   uint64_t actual_tokens, int http_status);

/* Registry mutation (called from Python at load time, not hot path). */
FREELINE_API int freeline_register_provider(const char *name, uint32_t equiv_class);
FREELINE_API int freeline_register_key(const char *provider, const char *label,
                        const uint8_t key_hash[16],
                        const uint64_t caps[FREELINE_W_COUNT],
                        const uint64_t periods_ns[FREELINE_W_COUNT],
                        uint32_t concurrent_cap);

/* Read-only: used by 'freeline status'. Caller supplies buffer. */
FREELINE_API int freeline_snapshot(freeline_state_t *out);

#endif /* FREELINE_H */
