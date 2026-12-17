#ifndef STORE_GATE_H
#define STORE_GATE_H

#include <stdint.h>

// =============================================================================
// store_gate.h -- lock-contention decision logic for SessionStore (v3.0-rc2)
//
// Header-only, no Arduino types, no heap, no Serial: compiled directly by
// both session_store.cpp (the firmware) and test/test_store_gate_native so a
// test can never drift from the code that runs on the device.
//
// Why this exists: the 2026-12 field incident showed the uploader reading an
// EMPTY pending listing while the recorder's append() held mutex_. That
// empty listing was not "queue empty" -- it was "lock busy", and the
// uploader re-POSTed files the server already held (409 storm). The store's
// uploader-path operations now retry the lock a bounded number of times
// with exponential backoff, and a listing that is STILL not authoritative
// after the bounded relist ends the cycle with a terminal lock_busy skip
// instead of guessing.
//
// Worst-case budget per retried operation:
//   LOCK_RETRY_MAX_ATTEMPTS x waitMs(250) + sum of backoff delays
//   = 4 x 250 + (150 + 300 + 600) = 2050 ms -- far inside TASK_WDT_TIMEOUT_S
//   (60 s), and the uploader pets the WDT between relist attempts anyway.
// =============================================================================

namespace sgate {

// Number of lock acquisition attempts for a retried (uploader-path) op.
// Attempt 1 is the immediate take; attempts 2..4 are delayed retries.
constexpr uint32_t LOCK_RETRY_MAX_ATTEMPTS = 4;

// Backoff ladder between attempts, in ms: 150, 300, 600, then capped.
constexpr uint32_t LOCK_RETRY_BASE_MS = 150;
constexpr uint32_t LOCK_RETRY_CAP_MS  = 600;

// How many extra listings runOnce() performs when a listing came back
// empty-but-not-authoritative (lock busy) before declaring lock_busy.
constexpr uint32_t EMPTY_RELIST_MAX = 3;

// Pause between relists (ms). A relist only re-runs a directory walk, and
// the recorder's append() hold window is bounded by one CSV row write, so
// a 200 ms gap is usually enough to see a listing that is now
// authoritative -- the 2026-12 field incident recovered on the first one.
constexpr uint32_t RELIST_DELAY_MS = 200;

// Delay before the retry FOLLOWING failed attempt number `attempt`
// (1-based). Doubling ladder clamped at the cap; the loop form is used
// instead of a shift so absurd attempt values cannot overflow.
//   attempt 1 -> 150, 2 -> 300, 3 -> 600, 4+ -> 600 (cap holds)
inline uint32_t lockRetryDelayMs(uint32_t attempt) {
    uint32_t d = LOCK_RETRY_BASE_MS;
    for (uint32_t i = 1; i < attempt && d < LOCK_RETRY_CAP_MS; ++i) {
        d *= 2;
        if (d > LOCK_RETRY_CAP_MS) d = LOCK_RETRY_CAP_MS;
    }
    return d;
}

// True when another attempt is allowed. `attempt` is the count of attempts
// already made (1-based); `maxAttempts` is LOCK_RETRY_MAX_ATTEMPTS.
// maxAttempts == 1 reproduces the legacy fast-fail behavior exactly, which
// is what the non-uploader Lock sites (append, appendEvent, resumeIfActive,
// wipeAll, removeSession) and the waitMs=0 activeId probe must keep.
inline bool shouldRetryLock(uint32_t attempt, uint32_t maxAttempts) {
    return attempt < maxAttempts;
}

// True when another bounded relist is allowed for an empty-but-lock-busy
// listing. `attempt` is the count of relist attempts already made.
inline bool shouldRelistEmpty(uint32_t attempt, uint32_t maxRelist) {
    return attempt < maxRelist;
}

// True when a pending listing is authoritative:
//  - a NON-EMPTY result always means the lock was acquired (busy could not
//    have produced rows), so it is trusted whatever the busy counter did;
//  - an EMPTY result is trusted only when no TERMINAL lock-busy was recorded
//    during the listing window (busyBefore == busyAfter) -- then "empty"
//    genuinely means "queue empty" and not "lock busy, queue UNKNOWN".
// runOnce() gates BOTH the queued_ publish and the terminal lock_busy skip
// on this one predicate, so the two can never disagree.
inline bool listingAuthoritative(bool empty, uint32_t busyBefore, uint32_t busyAfter) {
    return !empty || busyBefore == busyAfter;
}

} // namespace sgate

#endif // STORE_GATE_H