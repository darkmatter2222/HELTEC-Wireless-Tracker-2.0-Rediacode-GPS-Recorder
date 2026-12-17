// Unit tests for the v3.0-rc2 lock-contention gate in src/store_gate.h.
//
// These include the REAL header (not a copy) so the assertions apply to the
// code that actually runs on the device. Run with: pio test -e native
//
// Reference data is the 2026-12 field incident (the 409 storm): the uploader's
// listPendingUploads() returned {} while the recorder's append() held mutex_,
// so a NON-EMPTY queue looked empty; the uploader concluded "nothing queued",
// later re-POSTed files the server already held, and every re-POST answered
// 409. The gate (a) retries the lock a bounded number of times with a doubling
// backoff ladder, (b) relists an empty-but-untrusted listing a bounded number
// of times, and (c) ends the cycle with a terminal lock_busy skip instead of
// guessing when the listing never became authoritative.

#include <unity.h>
#include <stdint.h>

#include "../../src/store_gate.h"

// Task watchdog budget (src/config.h: TASK_WDT_TIMEOUT_S = 60). Kept as a
// literal here on purpose: the native suites must not pull in config.h.
static const uint32_t WDT_MS = 60000;

void setUp(void)    {}
void tearDown(void) {}

// ---------------------------------------------------------------------------
// Constants: pin every knob so a silent retune fails loudly.
// ---------------------------------------------------------------------------
void test_constants_pinned(void) {
    TEST_ASSERT_EQUAL_UINT32(4, sgate::LOCK_RETRY_MAX_ATTEMPTS);
    TEST_ASSERT_EQUAL_UINT32(150, sgate::LOCK_RETRY_BASE_MS);
    TEST_ASSERT_EQUAL_UINT32(600, sgate::LOCK_RETRY_CAP_MS);
    TEST_ASSERT_EQUAL_UINT32(3, sgate::EMPTY_RELIST_MAX);
    TEST_ASSERT_EQUAL_UINT32(200, sgate::RELIST_DELAY_MS);
    // Ladder sanity: base < cap, and the relist pause is a bounded, small
    // fixed wait -- never zero, never minutes. The full relist-loop time
    // budget is pinned in test_worst_case_op_budget and
    // test_chain_terminal_lock_busy_budget instead.
    TEST_ASSERT_TRUE(sgate::LOCK_RETRY_BASE_MS < sgate::LOCK_RETRY_CAP_MS);
    TEST_ASSERT_TRUE(sgate::RELIST_DELAY_MS > 0);
    TEST_ASSERT_TRUE(sgate::RELIST_DELAY_MS <= 1000);
}

// ---------------------------------------------------------------------------
// lockRetryDelayMs(attempt) -- 1-based doubling ladder, clamped at the cap.
// Derivation: d starts at 150; each loop iteration (attempt-1 of them) doubles
// while d < 600, clamping at 600.
// ---------------------------------------------------------------------------
void test_delay_attempt_1(void) {
    // attempt 1 -> no doubling iterations -> base.
    TEST_ASSERT_EQUAL_UINT32(150, sgate::lockRetryDelayMs(1));
}

void test_delay_attempt_2(void) {
    // attempt 2 -> one doubling: 150 * 2 = 300.
    TEST_ASSERT_EQUAL_UINT32(300, sgate::lockRetryDelayMs(2));
}

void test_delay_attempt_3(void) {
    // attempt 3 -> two doublings: 150 -> 300 -> 600 (lands exactly on cap).
    TEST_ASSERT_EQUAL_UINT32(600, sgate::lockRetryDelayMs(3));
}

void test_delay_attempt_4_cap_holds(void) {
    // attempt 4 -> third doubling would give 1200, but d already equals the
    // cap (600) so the `d < CAP` guard stops the ladder. Cap holds.
    TEST_ASSERT_EQUAL_UINT32(600, sgate::lockRetryDelayMs(4));
}

void test_delay_absurd_attempts_no_overflow(void) {
    // The loop form (not a shift) must not overflow for absurd attempt
    // values: every result is the cap. attempt=5, 100 and UINT32_MAX all
    // walk the same clamped ladder.
    TEST_ASSERT_EQUAL_UINT32(600, sgate::lockRetryDelayMs(5));
    TEST_ASSERT_EQUAL_UINT32(600, sgate::lockRetryDelayMs(100));
    TEST_ASSERT_EQUAL_UINT32(600, sgate::lockRetryDelayMs(UINT32_MAX));
    // Monotone non-decreasing across the whole reachable range.
    uint32_t prev = 0;
    for (uint32_t a = 1; a <= 64; ++a) {
        const uint32_t d = sgate::lockRetryDelayMs(a);
        TEST_ASSERT_TRUE(d >= prev);
        prev = d;
    }
}

// ---------------------------------------------------------------------------
// shouldRetryLock(attempt, maxAttempts) -- `attempt` is 1-based count of
// attempts already made; another attempt is allowed iff attempt < max.
// ---------------------------------------------------------------------------
void test_retry_legacy_fast_fail(void) {
    // maxAttempts == 1 reproduces the legacy single-take behavior EXACTLY:
    // after the first attempt no retry is allowed. This is what the
    // non-uploader Lock sites (append, appendEvent, resumeIfActive, wipeAll,
    // removeSession) and the waitMs=0 activeId probe rely on.
    TEST_ASSERT_FALSE(sgate::shouldRetryLock(1, 1));
    TEST_ASSERT_FALSE(sgate::shouldRetryLock(2, 1));
}

void test_retry_boundaries_max_4(void) {
    // Boundary walk for the uploader path (max = LOCK_RETRY_MAX_ATTEMPTS):
    // attempts 1, 2, 3 allow another try; attempt 4 (== max) is terminal.
    TEST_ASSERT_TRUE(sgate::shouldRetryLock(1, sgate::LOCK_RETRY_MAX_ATTEMPTS));
    TEST_ASSERT_TRUE(sgate::shouldRetryLock(2, sgate::LOCK_RETRY_MAX_ATTEMPTS));
    TEST_ASSERT_TRUE(sgate::shouldRetryLock(3, sgate::LOCK_RETRY_MAX_ATTEMPTS));
    TEST_ASSERT_FALSE(sgate::shouldRetryLock(4, sgate::LOCK_RETRY_MAX_ATTEMPTS));
    TEST_ASSERT_FALSE(sgate::shouldRetryLock(5, sgate::LOCK_RETRY_MAX_ATTEMPTS));
}

void test_retry_degenerate_inputs(void) {
    // attempt == 0 with a real max: 0 < 4 -> allowed (the "zero attempts
    // made yet" reading; the firmware never passes 0, but the comparison is
    // pinned anyway).
    TEST_ASSERT_TRUE(sgate::shouldRetryLock(0, 4));
    // maxAttempts == 0: unsigned attempt < 0 is never true -> never retry,
    // for any attempt value. Degenerate input degrades to fast-fail, never
    // to an infinite loop.
    TEST_ASSERT_FALSE(sgate::shouldRetryLock(0, 0));
    TEST_ASSERT_FALSE(sgate::shouldRetryLock(1, 0));
    TEST_ASSERT_FALSE(sgate::shouldRetryLock(UINT32_MAX, 0));
}

// ---------------------------------------------------------------------------
// Worst-case time budget per retried store operation.
// Derivation (Lock take wait = 250 ms per attempt, terminal attempt has no
// trailing delay because shouldRetryLock(4, 4) is false):
//   4 attempts x 250 ms                       = 1000 ms
//   + delay after attempt 1 = 150 ms
//   + delay after attempt 2 = 300 ms
//   + delay after attempt 3 = 600 ms
//   = 2050 ms total, comfortably inside the 60 s task watchdog.
// ---------------------------------------------------------------------------
void test_worst_case_op_budget(void) {
    const uint32_t takeWait = 250;   // Lock default waitMs, all retry sites
    uint32_t total = sgate::LOCK_RETRY_MAX_ATTEMPTS * takeWait;
    for (uint32_t a = 1; a < sgate::LOCK_RETRY_MAX_ATTEMPTS; ++a)
        total += sgate::lockRetryDelayMs(a);
    TEST_ASSERT_EQUAL_UINT32(2050, total);   // 4*250 + 150+300+600
    // Headroom against the task watchdog is huge: the WDT window is petted
    // between relists anyway (esp_task_wdt_reset in the runOnce relist loop).
    TEST_ASSERT_TRUE(total < WDT_MS / 4);
}

// ---------------------------------------------------------------------------
// shouldRelistEmpty(attempt, maxRelist) -- `attempt` is the count of relist
// passes already made; another relist is allowed iff attempt < max.
// ---------------------------------------------------------------------------
void test_relist_boundaries(void) {
    // With EMPTY_RELIST_MAX = 3: relists 0, 1, 2 are allowed; relist 3 is
    // terminal -> at most 3 relists, hence at most 4 listings per cycle.
    TEST_ASSERT_TRUE(sgate::shouldRelistEmpty(0, sgate::EMPTY_RELIST_MAX));
    TEST_ASSERT_TRUE(sgate::shouldRelistEmpty(1, sgate::EMPTY_RELIST_MAX));
    TEST_ASSERT_TRUE(sgate::shouldRelistEmpty(2, sgate::EMPTY_RELIST_MAX));
    TEST_ASSERT_FALSE(sgate::shouldRelistEmpty(3, sgate::EMPTY_RELIST_MAX));
    TEST_ASSERT_FALSE(sgate::shouldRelistEmpty(4, sgate::EMPTY_RELIST_MAX));
}

void test_relist_degenerate_inputs(void) {
    // maxRelist == 0 -> never relist (disables the second line of defense,
    // leaving only the store-side retry lock + terminal skip).
    TEST_ASSERT_FALSE(sgate::shouldRelistEmpty(0, 0));
    TEST_ASSERT_FALSE(sgate::shouldRelistEmpty(UINT32_MAX, 0));
    // maxRelist == 1 -> exactly one relist pass.
    TEST_ASSERT_TRUE(sgate::shouldRelistEmpty(0, 1));
    TEST_ASSERT_FALSE(sgate::shouldRelistEmpty(1, 1));
}

void test_relist_loop_executes_exactly_max(void) {
    // Replay runOnce()'s loop shape with a stub that is ALWAYS eligible for
    // a relist (empty + untrusted), and count the iterations. The loop must
    // run exactly EMPTY_RELIST_MAX times -- never more (bounded), never
    // fewer (the whole point of the relist is to give contention a chance
    // to clear before declaring lock_busy).
    uint32_t relists = 0;
    bool pendingEmpty = true;
    bool untrusted = true;   // stub: busy counter always moves
    for (; pendingEmpty && untrusted
          && sgate::shouldRelistEmpty(relists, sgate::EMPTY_RELIST_MAX);
         ++relists) {
        // body: delay + relist would go here; the stub changes nothing.
    }
    TEST_ASSERT_EQUAL_UINT32(sgate::EMPTY_RELIST_MAX, relists);
    // 3 relists x RELIST_DELAY_MS = 600 ms of pause in the worst case.
    TEST_ASSERT_EQUAL_UINT32(600, sgate::EMPTY_RELIST_MAX * sgate::RELIST_DELAY_MS);
}

// ---------------------------------------------------------------------------
// listingAuthoritative(empty, busyBefore, busyAfter) -- the single predicate
// runOnce() uses for BOTH the queued_ publish and the terminal lock_busy
// skip (the skip is its negation, so the two can never disagree).
// ---------------------------------------------------------------------------
void test_authoritative_nonempty_always_trusted(void) {
    // A non-empty listing means the lock WAS acquired (a busy lock returns
    // no rows), so it is trusted whatever the busy counter did. First arg
    // is `empty`: a non-empty listing passes false.
    TEST_ASSERT_TRUE(sgate::listingAuthoritative(false, 7, 7));
    TEST_ASSERT_TRUE(sgate::listingAuthoritative(false, 7, 99));
    TEST_ASSERT_TRUE(sgate::listingAuthoritative(false, 0, UINT32_MAX));
}

void test_authoritative_empty_requires_quiet_window(void) {
    // Empty listing: first arg is `empty` = true. Counter unchanged during
    // the window -> genuinely empty.
    TEST_ASSERT_TRUE(sgate::listingAuthoritative(true, 7, 7));
    TEST_ASSERT_TRUE(sgate::listingAuthoritative(true, UINT32_MAX, UINT32_MAX));
    // Empty + a terminal busy recorded during the window -> UNKNOWN.
    TEST_ASSERT_FALSE(sgate::listingAuthoritative(true, 7, 8));
    TEST_ASSERT_FALSE(sgate::listingAuthoritative(true, 0, 1));
    // Wraparound of the busy counter mid-window: before != after -> treated
    // as untrusted (conservative; the counter would need 2^32 terminal busies
    // to wrap, but the equality comparison is wrap-safe either way).
    TEST_ASSERT_FALSE(sgate::listingAuthoritative(true, UINT32_MAX, 0));
    TEST_ASSERT_FALSE(sgate::listingAuthoritative(true, 1, 0));
}

// ---------------------------------------------------------------------------
// Chained scenarios walking runOnce()'s decision path with the REAL gate
// functions. The store behavior is stubbed locally (a listing either hits a
// terminal busy -- counter advances, rows stay empty -- or acquires the lock
// and returns rows); every DECISION comes from src/store_gate.h.
// ---------------------------------------------------------------------------
void test_chain_lock_recovers_midway(void) {
    // Contention clears on the first relist: listing 1 is empty+busy, the
    // relist acquires the lock and sees 2 pending files. Stub ordering
    // mirrors runOnce(): the busy mark is stamped BEFORE each listing runs,
    // so a listing that records a terminal busy moves the counter PAST the
    // mark (that inequality is what keeps the relist loop going).
    uint32_t busy = 42;            // terminal-busy counter
    uint32_t busyMark = busy;      // mark before listing 1
    ++busy;                        // listing 1 terminally busy -> counter 43
    bool pendingEmpty = true;      // stub: a busy listing returns no rows

    uint32_t relists = 0;
    for (; pendingEmpty && busy != busyMark
          && sgate::shouldRelistEmpty(relists, sgate::EMPTY_RELIST_MAX);
         ++relists) {
        busyMark = busy;           // stamp mark, then the relist listing runs
        // Contention cleared: this listing acquires the lock and sees files.
        const uint32_t rows = 2;
        pendingEmpty = (rows == 0);   // false
    }
    // Loop exits on the non-empty listing: exactly one relist was needed.
    TEST_ASSERT_EQUAL_UINT32(1, relists);
    TEST_ASSERT_FALSE(pendingEmpty);
    // Publish gate: non-empty is authoritative regardless of the counter.
    TEST_ASSERT_TRUE(sgate::listingAuthoritative(pendingEmpty, busyMark, busy));
    // Terminal skip must NOT fire (it is the negation of the publish gate).
    TEST_ASSERT_FALSE(!sgate::listingAuthoritative(pendingEmpty, busyMark, busy));
}

void test_chain_terminal_lock_busy_budget(void) {
    // Every listing terminally busy: the relist loop must exhaust
    // EMPTY_RELIST_MAX and the cycle must end on the terminal skip.
    uint32_t busy = 10;
    uint32_t busyMark = busy;      // mark before listing 1
    ++busy;                        // listing 1 terminally busy -> 11
    bool pendingEmpty = true;      // every stubbed listing stays empty

    uint32_t relists = 0;
    for (; pendingEmpty && busy != busyMark
          && sgate::shouldRelistEmpty(relists, sgate::EMPTY_RELIST_MAX);
         ++relists) {
        busyMark = busy;           // stamp mark, then the relist listing runs
        ++busy;                    // ...and is terminally busy again
    }
    TEST_ASSERT_EQUAL_UINT32(3, relists);          // == EMPTY_RELIST_MAX
    TEST_ASSERT_EQUAL_UINT32(14, busy);            // 10 + 1 initial + 3 relist busies
    TEST_ASSERT_EQUAL_UINT32(13, busyMark);        // mark stamped before last listing

    // Listing never authoritative -> queued_ NOT published, terminal skip
    // fires (negation of the publish predicate -- same call, same args).
    const bool trusted = sgate::listingAuthoritative(pendingEmpty, busyMark, busy);
    TEST_ASSERT_FALSE(trusted);
    TEST_ASSERT_TRUE(!trusted);                    // the skip's own condition

    // Worst-case elapsed window: 4 listings x 2050 ms + 3 relist pauses
    // x 200 ms = 8800 ms, still far inside the 60 s task watchdog.
    //   4 * 2050 = 8200;  3 * 200 = 600;  total 8800 ms.
    const uint32_t worstMs =
        (sgate::EMPTY_RELIST_MAX + 1) * 2050 + sgate::EMPTY_RELIST_MAX * sgate::RELIST_DELAY_MS;
    TEST_ASSERT_EQUAL_UINT32(8800, worstMs);
    TEST_ASSERT_TRUE(worstMs < WDT_MS / 4);
}

int main(int, char**) {
    UNITY_BEGIN();

    RUN_TEST(test_constants_pinned);
    RUN_TEST(test_delay_attempt_1);
    RUN_TEST(test_delay_attempt_2);
    RUN_TEST(test_delay_attempt_3);
    RUN_TEST(test_delay_attempt_4_cap_holds);
    RUN_TEST(test_delay_absurd_attempts_no_overflow);
    RUN_TEST(test_retry_legacy_fast_fail);
    RUN_TEST(test_retry_boundaries_max_4);
    RUN_TEST(test_retry_degenerate_inputs);
    RUN_TEST(test_worst_case_op_budget);
    RUN_TEST(test_relist_boundaries);
    RUN_TEST(test_relist_degenerate_inputs);
    RUN_TEST(test_relist_loop_executes_exactly_max);
    RUN_TEST(test_authoritative_nonempty_always_trusted);
    RUN_TEST(test_authoritative_empty_requires_quiet_window);
    RUN_TEST(test_chain_lock_recovers_midway);
    RUN_TEST(test_chain_terminal_lock_busy_budget);

    return UNITY_END();
}