#pragma once
#include "shengkeys_hall.h"

#define MASK_VOL_UP   1U
#define MASK_VOL_DOWN 2U
#define MASK_VOLUME   3U
#define MASK_POWER    4U

/* Report 3 on vendor page FF58, usage 1. Renew the feature every 3 s.
 * A stopped control center must not permanently take over the physical keys. */
#define CHORD_REPORT 3U
#define CHORD_TIMEOUT_MS 12000ULL
static inline uint32_t chord_mask(uint64_t lease, uint64_t now_ms) {
    return now_ms - (lease >> 2) < CHORD_TIMEOUT_MS ? (uint32_t)(lease & MASK_VOLUME) : 0U;
}

typedef struct {
    uint32_t deferred;
    uint32_t consumed;
    uint32_t hidden_volume;
} CHORD_STATE;

typedef struct {
    uint32_t volume_changed, volume;
    uint32_t power_down, power_up;
    uint32_t chord;
} KEY_EVENTS;

/* Only defer Power while the screen is on and a listener is present.
 * Volume alone (including hold/repeat) always goes straight to Windows. */
static inline KEY_EVENTS keys_transition(CHORD_STATE *s, uint32_t prev, uint32_t cur, uint32_t enabled, uint8_t power) {
    KEY_EVENTS e = {0};
    uint32_t old_volume = prev & MASK_VOLUME & ~s->hidden_volume;
    s->hidden_volume &= cur;
    if ((cur & MASK_POWER) && !(prev & MASK_POWER)) {
        s->deferred = power == SHENG_SYSTEM_POWER && enabled && !(prev & MASK_VOLUME);
        s->consumed = 0U;
        e.power_down = s->deferred ? 0U : power;
    }
    if (s->deferred && (cur & MASK_POWER)) {
        uint32_t pressed = cur & ~prev & MASK_VOLUME;
        if ((pressed == MASK_VOL_UP || pressed == MASK_VOL_DOWN) && (pressed & enabled)) {
            e.chord = pressed;
            s->hidden_volume |= pressed;
            s->consumed = 1U;
        }
    }
    if ((prev & MASK_POWER) && !(cur & MASK_POWER)) {
        e.power_down = s->deferred && !s->consumed;
        e.power_up = !s->consumed;
        s->deferred = s->consumed = 0U;
    }
    e.volume = cur & MASK_VOLUME & ~s->hidden_volume;
    e.volume_changed = e.volume != old_volume;
    return e;
}
