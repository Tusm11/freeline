/*
 * freeline core - quota engine implementation.
 *
 * Portable across POSIX (Linux/macOS) and Windows via platform.h.
 *
 * Concurrency model:
 *   - A single mmap'd state file is the source of truth.
 *   - All check/commit/register ops take an exclusive whole-file lock
 *     (flock on POSIX, LockFileEx on Windows). Scale target is dozens
 *     of req/s on free tiers, so whole-file locking is fine.
 *
 * Reservation model:
 *   - check() deducts 1 token from RPM/RPD (every request = 1 request, known
 *     at check time), does NOT deduct from TPM/monthly (token cost unknown
 *     until response), and increments in_flight.
 *   - commit() deducts actual_tokens from TPM/monthly, decrements in_flight.
 *     On HTTP 429: refunds the RPM/RPD deduction (request didn't go through)
 *     and marks the key disabled for an exponential-backoff interval.
 */

/* Feature-test macros must precede every system header, which includes the
 * transitive ones pulled in by freeline.h (stdint.h → features.h on glibc).
 * Defining them in platform.h is too late: by then the headers have already
 * committed to a default feature set that lacks clock_gettime/flock. */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#endif

#include "freeline.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* --- globals (one per process; this is a client-side gateway, not a server) --- */

static fl_file_t         g_file  = FL_INVALID_FILE;
static freeline_state_t *g_state = NULL;
static size_t            g_size   = 0;

/* --- utils --- */

/* Realtime (wall-clock) ns. Used throughout because:
 *   - RPD/MONTH need calendar alignment (midnight UTC resets)
 *   - If the laptop sleeps for 8h, we want refills to reflect that
 *   - NTP jumps are small and bounded; a token bucket tolerates them */
static uint64_t
now_wall_ns(void)
{
    struct timespec ts;
    /* clock_gettime(CLOCK_REALTIME) is portable: POSIX, and MSVC
     * since VS 2015 via timespec_get() fallback. Use timespec_get()
     * for strict portability. */
#if defined(_WIN32)
    timespec_get(&ts, TIME_UTC);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
day_differs_utc(uint64_t ns_a, uint64_t ns_b)
{
    struct tm ta, tb;
    fl_gmtime((time_t)(ns_a / 1000000000ULL), &ta);
    fl_gmtime((time_t)(ns_b / 1000000000ULL), &tb);
    return ta.tm_year != tb.tm_year || ta.tm_yday != tb.tm_yday;
}

static int
month_differs_utc(uint64_t ns_a, uint64_t ns_b)
{
    struct tm ta, tb;
    fl_gmtime((time_t)(ns_a / 1000000000ULL), &ta);
    fl_gmtime((time_t)(ns_b / 1000000000ULL), &tb);
    return ta.tm_year != tb.tm_year || ta.tm_mon != tb.tm_mon;
}

/* RPM/TPM are rate-limited: token-bucket refill. RPD/MONTH are quota-limited:
 * tokens reset to cap at the calendar boundary. */
static void
refill_window(freeline_window_t *w, freeline_window_kind_t kind, uint64_t now_ns)
{
    if (w->cap == 0 || w->period_ns == 0) return;
    if (now_ns <= w->last_refill_ns) {
        w->last_refill_ns = now_ns;
        return;
    }

    if (kind == FREELINE_W_RPD) {
        if (day_differs_utc(w->last_refill_ns, now_ns)) w->tokens = w->cap;
        w->last_refill_ns = now_ns;
        return;
    }
    if (kind == FREELINE_W_MONTH) {
        if (month_differs_utc(w->last_refill_ns, now_ns)) w->tokens = w->cap;
        w->last_refill_ns = now_ns;
        return;
    }

    uint64_t elapsed = now_ns - w->last_refill_ns;
    uint64_t added = fl_muldiv64(elapsed, w->cap, w->period_ns);
    if (added > w->cap) added = w->cap;

    uint64_t headroom = w->cap - w->tokens;
    if (added > headroom)
        w->tokens = w->cap;
    else
        w->tokens += added;

    w->last_refill_ns = now_ns;
}

static void
refill_all(freeline_key_state_t *k, uint64_t now_ns)
{
    for (int i = 0; i < FREELINE_W_COUNT; i++) {
        refill_window(&k->windows[i], (freeline_window_kind_t)i, now_ns);
    }
}

static int
key_has_budget(const freeline_key_state_t *k, uint64_t token_cost, uint64_t now_ns)
{
    if (!k->active) return 0;
    if (k->disabled_until_ns > now_ns) return 0;
    if (k->concurrent_cap && k->in_flight >= k->concurrent_cap) return 0;

    const freeline_window_t *w;

    w = &k->windows[FREELINE_W_RPM];   if (w->cap && w->tokens < 1)          return 0;
    w = &k->windows[FREELINE_W_RPD];   if (w->cap && w->tokens < 1)          return 0;
    w = &k->windows[FREELINE_W_TPM];   if (w->cap && w->tokens < token_cost) return 0;
    w = &k->windows[FREELINE_W_MONTH]; if (w->cap && w->tokens < token_cost) return 0;

    return 1;
}

/* How long until next UTC midnight from now_ns. */
static uint64_t
ns_to_next_utc_midnight(uint64_t now_ns)
{
    struct tm tm_now;
    fl_gmtime((time_t)(now_ns / 1000000000ULL), &tm_now);
    uint64_t secs_into_day = (uint64_t)tm_now.tm_hour * 3600
                           + (uint64_t)tm_now.tm_min  * 60
                           + (uint64_t)tm_now.tm_sec;
    return (86400ULL - secs_into_day) * 1000000000ULL;
}

static uint64_t
ns_to_next_utc_month(uint64_t now_ns)
{
    struct tm tm_now;
    fl_gmtime((time_t)(now_ns / 1000000000ULL), &tm_now);
    static const int days_in_month[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int y = tm_now.tm_year + 1900;
    int is_leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    int dim = days_in_month[tm_now.tm_mon] + (tm_now.tm_mon == 1 && is_leap ? 1 : 0);
    int days_left = dim - tm_now.tm_mday;
    uint64_t secs_into_day = (uint64_t)tm_now.tm_hour * 3600
                           + (uint64_t)tm_now.tm_min  * 60
                           + (uint64_t)tm_now.tm_sec;
    uint64_t secs_left = (uint64_t)days_left * 86400 + (86400 - secs_into_day);
    return secs_left * 1000000000ULL;
}

static uint64_t
key_retry_ns(const freeline_key_state_t *k, uint64_t token_cost, uint64_t now_ns)
{
    uint64_t wait = 0;

    if (k->disabled_until_ns > now_ns) {
        wait = k->disabled_until_ns - now_ns;
    }

    for (int i = 0; i < FREELINE_W_COUNT; i++) {
        const freeline_window_t *w = &k->windows[i];
        if (!w->cap || !w->period_ns) continue;

        uint64_t need = (i == FREELINE_W_RPM || i == FREELINE_W_RPD) ? 1 : token_cost;
        if (w->tokens >= need) continue;

        uint64_t window_wait;
        if (i == FREELINE_W_RPD) {
            window_wait = ns_to_next_utc_midnight(now_ns);
        } else if (i == FREELINE_W_MONTH) {
            window_wait = ns_to_next_utc_month(now_ns);
        } else {
            uint64_t deficit = need - w->tokens;
            window_wait = fl_muldiv64(deficit, w->period_ns, w->cap);
        }
        if (window_wait > wait) wait = window_wait;
    }

    return wait;
}

static void
deduct_request(freeline_key_state_t *k)
{
    if (k->windows[FREELINE_W_RPM].cap && k->windows[FREELINE_W_RPM].tokens >= 1)
        k->windows[FREELINE_W_RPM].tokens -= 1;
    if (k->windows[FREELINE_W_RPD].cap && k->windows[FREELINE_W_RPD].tokens >= 1)
        k->windows[FREELINE_W_RPD].tokens -= 1;
}

static void
refund_request(freeline_key_state_t *k)
{
    freeline_window_t *w;
    w = &k->windows[FREELINE_W_RPM]; if (w->cap && w->tokens + 1 <= w->cap) w->tokens += 1;
    w = &k->windows[FREELINE_W_RPD]; if (w->cap && w->tokens + 1 <= w->cap) w->tokens += 1;
}

static void
deduct_tokens(freeline_key_state_t *k, uint64_t actual_tokens)
{
    freeline_window_t *w;
    w = &k->windows[FREELINE_W_TPM];
    if (w->cap) w->tokens = (actual_tokens > w->tokens) ? 0 : w->tokens - actual_tokens;
    w = &k->windows[FREELINE_W_MONTH];
    if (w->cap) w->tokens = (actual_tokens > w->tokens) ? 0 : w->tokens - actual_tokens;
}

static freeline_provider_t *
find_provider(const char *name)
{
    for (uint32_t i = 0; i < g_state->num_providers; i++) {
        if (strncmp(g_state->providers[i].name, name, FREELINE_NAME_LEN) == 0)
            return &g_state->providers[i];
    }
    return NULL;
}

/* --- open/close --- */

int
freeline_open(const char *path)
{
    if (g_state) return 0;

    g_size = sizeof(freeline_state_t);
    g_file = fl_open_rw(path);
    if (!fl_file_valid(g_file)) return -1;

    uint64_t sz;
    if (fl_size(g_file, &sz) < 0) goto fail;
    if (sz < g_size) {
        if (fl_truncate(g_file, g_size) < 0) goto fail;
    }

    g_state = (freeline_state_t *)fl_mmap(g_file, g_size);
    if (!g_state) goto fail;

    if (g_state->magic != FREELINE_MAGIC) {
        memset(g_state, 0, g_size);
        g_state->magic      = FREELINE_MAGIC;
        g_state->version    = FREELINE_VERSION;
        g_state->created_ns = now_wall_ns();
    } else if (g_state->version != FREELINE_VERSION) {
        goto fail;
    }

    return 0;

fail:
    if (g_state) { fl_munmap(g_state, g_size); g_state = NULL; }
    fl_close(g_file); g_file = (fl_file_t)FL_INVALID_FILE;
    return -1;
}

void
freeline_close(void)
{
    if (g_state) { fl_munmap(g_state, g_size); g_state = NULL; }
    if (fl_file_valid(g_file)) { fl_close(g_file); g_file = (fl_file_t)FL_INVALID_FILE; }
}

/* --- registration --- */

int
freeline_register_provider(const char *name, uint32_t equiv_class)
{
    if (!g_state) return -1;
    if (fl_lock(g_file) < 0) return -1;

    int rc = -1;
    if (find_provider(name)) { rc = 0; goto out; }

    if (g_state->num_providers >= FREELINE_MAX_PROVIDERS) goto out;

    freeline_provider_t *p = &g_state->providers[g_state->num_providers++];
    memset(p, 0, sizeof(*p));
    strncpy(p->name, name, FREELINE_NAME_LEN - 1);
    p->equiv_class = equiv_class;
    g_state->updated_ns = now_wall_ns();
    rc = 0;

out:
    fl_unlock(g_file);
    return rc;
}

int
freeline_register_key(const char *provider, const char *label,
                      const uint8_t key_hash[16],
                      const uint64_t caps[FREELINE_W_COUNT],
                      const uint64_t periods_ns[FREELINE_W_COUNT],
                      uint32_t concurrent_cap)
{
    if (!g_state) return -1;
    if (fl_lock(g_file) < 0) return -1;

    int rc = -1;
    freeline_provider_t *p = find_provider(provider);
    if (!p) goto out;

    /* Idempotent: skip if a key with this label already exists. */
    for (uint32_t i = 0; i < p->num_keys; i++) {
        if (strncmp(p->keys[i].label, label, FREELINE_NAME_LEN) == 0) { rc = 0; goto out; }
    }
    if (p->num_keys >= FREELINE_MAX_KEYS) goto out;

    uint64_t now = now_wall_ns();
    freeline_key_state_t *k = &p->keys[p->num_keys++];
    memset(k, 0, sizeof(*k));
    strncpy(k->label, label, FREELINE_NAME_LEN - 1);
    memcpy(k->key_hash, key_hash, 16);
    k->active = 1;
    k->concurrent_cap = concurrent_cap;

    for (int i = 0; i < FREELINE_W_COUNT; i++) {
        if (caps[i] == 0 || periods_ns[i] == 0) continue;
        freeline_window_t *w = &k->windows[i];
        w->cap            = caps[i];
        w->tokens         = caps[i];
        w->period_ns      = periods_ns[i];
        w->last_refill_ns = now;
    }

    g_state->updated_ns = now;
    rc = 0;

out:
    fl_unlock(g_file);
    return rc;
}

/* --- hot path --- */

freeline_decision_t
freeline_check(const char *selector, uint64_t token_cost)
{
    freeline_decision_t d;
    memset(&d, 0, sizeof(d));

    if (!g_state)              { d.status = FREELINE_IO; return d; }
    if (fl_lock(g_file) < 0)   { d.status = FREELINE_IO; return d; }

    uint64_t now = now_wall_ns();

    /* Selector forms:
     *   "provider:name"          → any key under that provider
     *   "class:N"                → any key under any provider in class N
     *   "key:provider/keylabel"  → exact (provider, key) pin (used for per-model)
     *   "name"                   → same as "provider:name" (sugar)
     */
    int pin_provider = 1;
    int pin_key = 0;
    uint32_t target_class = 0;
    const char *target_name = selector;
    const char *target_key  = NULL;

    if (strncmp(selector, "provider:", 9) == 0) {
        target_name = selector + 9;
    } else if (strncmp(selector, "class:", 6) == 0) {
        pin_provider = 0;
        target_class = (uint32_t)atoi(selector + 6);
    } else if (strncmp(selector, "key:", 4) == 0) {
        pin_key = 1;
        target_name = selector + 4;
        const char *slash = strchr(target_name, '/');
        if (slash) {
            static char prov_buf[FREELINE_NAME_LEN];
            size_t n = (size_t)(slash - target_name);
            if (n >= FREELINE_NAME_LEN) n = FREELINE_NAME_LEN - 1;
            memcpy(prov_buf, target_name, n);
            prov_buf[n] = '\0';
            target_name = prov_buf;
            target_key  = slash + 1;
        }
    }

    uint64_t best_wait = (uint64_t)-1;
    int found_candidate = 0;

    for (uint32_t pi = 0; pi < g_state->num_providers; pi++) {
        freeline_provider_t *p = &g_state->providers[pi];

        if (pin_key || pin_provider) {
            if (strncmp(p->name, target_name, FREELINE_NAME_LEN) != 0) continue;
        } else {
            if (p->equiv_class != target_class) continue;
        }

        for (uint32_t ki = 0; ki < p->num_keys; ki++) {
            freeline_key_state_t *k = &p->keys[ki];
            if (pin_key && target_key && strncmp(k->label, target_key, FREELINE_NAME_LEN) != 0)
                continue;
            refill_all(k, now);

            if (key_has_budget(k, token_cost, now)) {
                deduct_request(k);
                k->in_flight++;
                k->total_requests++;
                k->last_used_ns = now;
                d.status = FREELINE_OK;
                d.provider_idx = pi;
                d.key_idx = ki;
                snprintf(d.reason, sizeof(d.reason), "%s/%s", p->name, k->label);
                goto done;
            }

            found_candidate = 1;
            uint64_t w = key_retry_ns(k, token_cost, now);
            if (w < best_wait) best_wait = w;
        }
    }

    if (!found_candidate) {
        d.status = FREELINE_NO_PROVIDER;
        snprintf(d.reason, sizeof(d.reason), "no provider matches '%s'", selector);
    } else {
        d.status = FREELINE_WAIT;
        d.retry_after_ns = best_wait;
        snprintf(d.reason, sizeof(d.reason), "all keys exhausted; retry in %llu ms",
                 (unsigned long long)(best_wait / 1000000));
    }

done:
    fl_unlock(g_file);
    return d;
}

void
freeline_commit(uint32_t provider_idx, uint32_t key_idx,
                uint64_t actual_tokens, int http_status)
{
    if (!g_state) return;
    if (provider_idx >= g_state->num_providers) return;
    if (fl_lock(g_file) < 0) return;

    freeline_provider_t *p = &g_state->providers[provider_idx];
    if (key_idx >= p->num_keys) { fl_unlock(g_file); return; }

    freeline_key_state_t *k = &p->keys[key_idx];
    uint64_t now = now_wall_ns();

    if (k->in_flight > 0) k->in_flight--;

    if (http_status == 429) {
        refund_request(k);
        k->total_429s++;
        uint64_t base_backoff_ns = 2ULL * 1000000000ULL;      /* 2 s */
        uint64_t max_backoff_ns  = 300ULL * 1000000000ULL;    /* 5 min */
        uint64_t shift = k->total_429s > 10 ? 10 : k->total_429s;
        uint64_t backoff = base_backoff_ns << (shift > 0 ? shift - 1 : 0);
        if (backoff > max_backoff_ns) backoff = max_backoff_ns;
        k->disabled_until_ns = now + backoff;
    } else if (http_status >= 200 && http_status < 300) {
        deduct_tokens(k, actual_tokens);
    } else {
        refund_request(k);  /* 5xx/network: don't deduct, don't back off */
    }

    g_state->updated_ns = now;
    fl_unlock(g_file);
}

int
freeline_snapshot(freeline_state_t *out)
{
    if (!g_state || !out) return -1;
    if (fl_lock(g_file) < 0) return -1;
    memcpy(out, g_state, g_size);
    fl_unlock(g_file);
    return 0;
}
