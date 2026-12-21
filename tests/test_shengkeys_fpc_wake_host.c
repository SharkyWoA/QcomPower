/* Exercise the exact predicate used under pending_lock in KeysFpcWakeCallback. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "shengkeys_hall.h"

static int fpc_wake_allow(uint64_t deadline_ms, uint32_t effective_lid_closed,
                          uint64_t last_ms, uint64_t now_ms)
{
    SHENGKEYS_HALL h = {0, effective_lid_closed, deadline_ms};
    return shengkeys_fpc_wake_allowed(&h, h.mask, last_ms, now_ms);
}

static void test_display_off_close(void)
{
    SHENGKEYS_HALL h;
    shengkeys_hall_init(&h, 0);
    /* TLMM may lead the Hall callback. */
    assert(!shengkeys_fpc_wake_allowed(&h, SHENG_HALL_LID, 0, 10));
    assert(!shengkeys_hall_update(&h, SHENG_HALL_LID, 20));
    assert(!shengkeys_fpc_wake_allowed(&h, 0, 0, 21));
    /* Watchdog sees display off and re-baselines instead of emitting sleep. */
    shengkeys_hall_init(&h, SHENG_HALL_LID);
    assert(!h.deadline_ms && !h.effective_lid_closed);
    assert(!shengkeys_fpc_wake_allowed(&h, h.mask, 0, 420));
    assert(shengkeys_fpc_wake_allowed(&h, SHENG_HALL_LID | SHENG_HALL_TABLET, 0, 421));
    assert(shengkeys_fpc_wake_allowed(&h, SHENG_HALL_TABLET, 0, 422));
    assert(!shengkeys_hall_update(&h, 0, 423));
    assert(shengkeys_fpc_wake_allowed(&h, 0, 0, 424));
}

static void test_first_touch_wakes(void)
{
    /* Display off, lid open, never woken before -> wake immediately. */
    assert(fpc_wake_allow(0, 0, 0, 0) == 1);
    assert(fpc_wake_allow(0, 0, 0, 50000) == 1);
}

static void test_resting_finger_throttled(void)
{
    /* Same output field (no wake) from two different inputs: just-woken and
     * still-inside-window must both be rejected, and the boundary must pass. */
    assert(fpc_wake_allow(0, 0, 10000, 10000) == 0); /* same instant */
    assert(fpc_wake_allow(0, 0, 10000, 11999) == 0); /* 1999 ms */
    assert(fpc_wake_allow(0, 0, 10000, 12000) == 1); /* exactly 2000 ms */
    assert(fpc_wake_allow(0, 0, 10000, 15000) == 1);
}

static void test_lid_close_vetoes_wake(void)
{
    /* Pending close (debounce running) and committed close both veto, even
     * when the throttle would otherwise allow a wake. */
    assert(fpc_wake_allow(10400, 0, 0, 10000) == 0);      /* pending close */
    assert(fpc_wake_allow(0, 1, 0, 10000) == 0);          /* committed sleep */
    assert(fpc_wake_allow(10400, 1, 0, 10000) == 0);      /* both */
    /* After the lid opens again the hall state clears and touch may wake. */
    assert(fpc_wake_allow(0, 0, 0, 20000) == 1);
}

static void test_clock_non_monotonic_guard(void)
{
    /* now < last (QPC wrap / reset) must not underflow into a huge delta. */
    assert(fpc_wake_allow(0, 0, 50000, 100) == 1);
}

static void test_wake_bit_matches_hall(void)
{
    /* The fingerprint path must emit the same bit the Hall open path emits. */
    SHENGKEYS_HALL h;
    shengkeys_hall_init(&h, 0);
    assert(shengkeys_hall_update(&h, SHENG_HALL_LID, 0) == 0);
    assert(shengkeys_hall_expire(&h, 400, SHENG_HALL_LID) == SHENG_SYSTEM_SLEEP);
    assert(shengkeys_hall_update(&h, 0, 500) == SHENG_SYSTEM_WAKE);
    assert(SHENG_SYSTEM_WAKE == 0x04U);
}

int main(void)
{
    test_display_off_close();
    test_first_touch_wakes();
    test_resting_finger_throttled();
    test_lid_close_vetoes_wake();
    test_clock_non_monotonic_guard();
    test_wake_bit_matches_hall();
    printf("PASS: test_shengkeys_fpc_wake_host\n");
    return 0;
}
