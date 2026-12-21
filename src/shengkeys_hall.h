/* Hall inputs are active bits from ShengHallState, after GPIO inversion. */
#ifndef SHENGKEYS_HALL_H
#define SHENGKEYS_HALL_H

#include <stdint.h>

#define SHENG_HALL_LID       1U
#define SHENG_HALL_TABLET    2U
#define SHENG_HALL_CLOSE_MS  400U

#define SHENG_SYSTEM_POWER   0x01U
#define SHENG_SYSTEM_SLEEP   0x02U
#define SHENG_SYSTEM_WAKE    0x04U

typedef struct {
    uint32_t mask;
    uint32_t effective_lid_closed; /* Only a committed sleep owns an open wake. */
    uint64_t deadline_ms;          /* Zero when no close is pending. */
} SHENGKEYS_HALL;

static inline void shengkeys_hall_init(SHENGKEYS_HALL *h, uint32_t live)
{
    h->mask = live & (SHENG_HALL_LID | SHENG_HALL_TABLET);
    h->effective_lid_closed = 0;
    h->deadline_ms = 0;
}

/* A repeated level (including the initial broadcast) never starts or
 * extends a timer. Tablet mode vetoes a close even with both pins low. */
static inline uint8_t shengkeys_hall_update(SHENGKEYS_HALL *h, uint32_t mask,
                                            uint64_t now_ms)
{
    mask &= SHENG_HALL_LID | SHENG_HALL_TABLET;
    if (mask == h->mask) return 0;
    h->mask = mask;
    if (mask == SHENG_HALL_LID) {
        h->deadline_ms = now_ms + SHENG_HALL_CLOSE_MS;
        return 0;
    }
    h->deadline_ms = 0;
    if (!h->effective_lid_closed) return 0;
    h->effective_lid_closed = 0;
    return SHENG_SYSTEM_WAKE;
}

static inline uint8_t shengkeys_hall_expire(SHENGKEYS_HALL *h, uint64_t now_ms,
                                            uint32_t live)
{
    if (!h->deadline_ms || now_ms < h->deadline_ms) return 0;
    h->deadline_ms = 0;
    h->mask = live & (SHENG_HALL_LID | SHENG_HALL_TABLET);
    if (h->mask != SHENG_HALL_LID) return 0;
    h->effective_lid_closed = 1;
    return SHENG_SYSTEM_SLEEP;
}

/* The worker may have cancelled the close before reading the buttons.
 * Keep the raw level so a duplicate close cannot undo a manual wake. */
static inline uint8_t shengkeys_hall_power(SHENGKEYS_HALL *h, int display_off,
                                           int cancelled_close)
{
    int wake = display_off || h->effective_lid_closed || cancelled_close || h->deadline_ms;
    h->deadline_ms = 0;
    h->effective_lid_closed = 0;
    return wake ? SHENG_SYSTEM_WAKE : SHENG_SYSTEM_POWER;
}

/* The watchdog can clear a pending close while the display is already
 * off. The physical lid still vetoes touch unless folded into tablet mode. */
static inline int shengkeys_fpc_wake_allowed(const SHENGKEYS_HALL *h, uint32_t live,
                                             uint64_t last_ms, uint64_t now_ms)
{
    return !h->deadline_ms && !h->effective_lid_closed &&
           (live & (SHENG_HALL_LID | SHENG_HALL_TABLET)) != SHENG_HALL_LID &&
           (!last_ms || now_ms < last_ms || now_ms - last_ms >= 2000U);
}

#endif
