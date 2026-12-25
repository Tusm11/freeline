/*
 * Minimal smoke test for the freeline core.
 * Covers: open/create, register, check path for OK/WAIT, 429 feedback loop,
 *         actual-token deduction on commit, persistence across close/reopen.
 * Not a full test suite — a sanity check we can run during development.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "freeline.h"
#include <stdio.h>
#include <string.h>
#if !defined(_WIN32)
#  include <unistd.h>
#else
#  include <io.h>
#  define unlink _unlink
#  include <process.h>
#endif
#include <assert.h>

#if defined(_WIN32)
#  define STATE_PATH "freeline.state"
#else
#  define STATE_PATH "/tmp/freeline.state"
#endif

static void
expect(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        _exit(1);
    }
    fprintf(stderr, "  ok: %s\n", msg);
}

int
main(void)
{
    unlink(STATE_PATH);  /* fresh */

    fprintf(stderr, "test 1: open / register / basic check\n");
    expect(freeline_open(STATE_PATH) == 0, "open fresh state");
    expect(freeline_register_provider("groq", 1) == 0, "register groq (class=1)");

    uint8_t hash[16] = {0};
    uint64_t caps[FREELINE_W_COUNT]       = {30, 14400, 6000, 0};
    /* 30 req / 60 s, 14400 req / 86400 s, 6000 tok / 60 s, no monthly */
    uint64_t periods[FREELINE_W_COUNT]    = {
        60ULL   * 1000000000ULL,
        86400ULL* 1000000000ULL,
        60ULL   * 1000000000ULL,
        0
    };
    expect(freeline_register_key("groq", "groq-main", hash, caps, periods, 4) == 0,
           "register groq-main key");

    freeline_decision_t d = freeline_check("groq", 100);
    expect(d.status == FREELINE_OK, "first check returns OK");
    expect(strstr(d.reason, "groq/groq-main") != NULL, "decision names provider/key");

    fprintf(stderr, "\ntest 2: exhaust RPM and expect WAIT\n");
    /* Already took one; take 29 more to exhaust RPM=30. */
    for (int i = 0; i < 29; i++) {
        d = freeline_check("groq", 10);
        if (d.status != FREELINE_OK) {
            fprintf(stderr, "    unexpected status %d at i=%d (%s)\n", d.status, i, d.reason);
            return 1;
        }
        freeline_commit(d.provider_idx, d.key_idx, 10, 200);
    }
    d = freeline_check("groq", 10);
    expect(d.status == FREELINE_WAIT, "31st request hits WAIT (RPM exhausted)");
    expect(d.retry_after_ns > 0, "WAIT carries a retry_after_ns");
    fprintf(stderr, "    retry in ~%llu ms\n", (unsigned long long)(d.retry_after_ns / 1000000));

    fprintf(stderr, "\ntest 3: 429 feedback disables key\n");
    /* Force a fresh key for this test. */
    freeline_close();
    unlink(STATE_PATH);
    expect(freeline_open(STATE_PATH) == 0, "reopen fresh");
    expect(freeline_register_provider("gemini", 1) == 0, "register gemini");
    expect(freeline_register_key("gemini", "gemini-main", hash, caps, periods, 4) == 0,
           "register gemini key");

    d = freeline_check("gemini", 10);
    expect(d.status == FREELINE_OK, "check returns OK");
    freeline_commit(d.provider_idx, d.key_idx, 10, 429);  /* provider said no */

    d = freeline_check("gemini", 10);
    /* Key is now disabled for ~2s. Should get WAIT. */
    expect(d.status == FREELINE_WAIT, "after 429 the key is disabled → WAIT");

    fprintf(stderr, "\ntest 4: persistence across close/reopen\n");
    freeline_close();
    expect(freeline_open(STATE_PATH) == 0, "reopen existing state");
    freeline_state_t snap;
    expect(freeline_snapshot(&snap) == 0, "snapshot");
    expect(snap.num_providers == 1, "provider survived restart");
    expect(snap.providers[0].num_keys == 1, "key survived restart");
    expect(snap.providers[0].keys[0].total_429s == 1, "429 counter survived");

    fprintf(stderr, "\ntest 5: equivalence class routing\n");
    unlink(STATE_PATH);
    freeline_close();
    expect(freeline_open(STATE_PATH) == 0, "reopen fresh");
    expect(freeline_register_provider("groq",   1) == 0, "groq in class 1");
    expect(freeline_register_provider("gemini", 1) == 0, "gemini in class 1");
    /* Give groq a tiny RPM so it exhausts fast. */
    uint64_t tiny_caps[FREELINE_W_COUNT]    = {2, 1000, 0, 0};
    uint64_t tiny_periods[FREELINE_W_COUNT] = {60ULL*1000000000ULL, 86400ULL*1000000000ULL, 0, 0};
    expect(freeline_register_key("groq",   "groq-k",   hash, tiny_caps, tiny_periods, 0) == 0, "groq key");
    expect(freeline_register_key("gemini", "gemini-k", hash, caps,      periods,      0) == 0, "gemini key");

    for (int i = 0; i < 2; i++) {
        d = freeline_check("class:1", 10);
        expect(d.status == FREELINE_OK, "class:1 picks a key");
        freeline_commit(d.provider_idx, d.key_idx, 10, 200);
    }
    d = freeline_check("class:1", 10);
    expect(d.status == FREELINE_OK, "class:1 falls over to gemini when groq exhausted");
    expect(strstr(d.reason, "gemini") != NULL, "picked gemini");

    freeline_close();
    unlink(STATE_PATH);

    fprintf(stderr, "\nall tests passed\n");
    return 0;
}
