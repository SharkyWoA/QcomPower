#pragma once
#include "shengkeys_hall.h"

#define MASK_VOL_UP   1U
#define MASK_VOL_DOWN 2U
#define MASK_VOLUME   3U
#define MASK_POWER    4U

/* Vendor page FF58, usage 1. The listener renews its mask every 3 s. */
#define CHORD_REPORT 3U
#define CHORD_TIMEOUT_MS 12000ULL

typedef struct {
    uint32_t mask, valid_mask;
} KEY_SAMPLE;

static inline uint32_t keys_merge_sample(uint32_t prev, KEY_SAMPLE sample) {
    return (prev & ~sample.valid_mask) | (sample.mask & sample.valid_mask);
}

typedef struct {
    uint8_t id, bits;
    uint8_t deferred; /* Start of an unread deferred Power pulse. */
} KEY_REPORT;

typedef struct {
    KEY_REPORT ring[8];
    uint32_t head, tail;
} KEY_QUEUE;

typedef struct {
    uint32_t last_mask;
    uint32_t deferred, consumed, cancelled, hidden_volume;
    uint32_t generation; /* Also read atomically at DIRQL by the Power ISR. */
    uint32_t mask;
    uint64_t renewed_ms;
    uint32_t display_registered, suspended;
    KEY_QUEUE queue;
} CHORD_STATE;

/* All state and queue operations run under pending_lock. Reserve two slots
 * for system down/up. A full queue cannot commit a vendor event. */
static inline int queue_report_locked(KEY_QUEUE *q, uint8_t id, uint8_t bits) {
    uint32_t count = q->head - q->tail;
    if (id == CHORD_REPORT && count >= 6U) return 0;
    if (id == 1U && count >= 6U) {
        for (uint32_t i = 1; i <= count; ++i) {
            KEY_REPORT *pkt = &q->ring[(q->head - i) & 7U];
            if (pkt->id == 1U) {
                pkt->bits = bits;
                return 1;
            }
        }
        return 0;
    }
    if (count == 8U) {
        /* System overflow must not evict a chord already acknowledged. */
        uint32_t i = q->tail;
        while (i != q->head && q->ring[i & 7U].id == CHORD_REPORT) ++i;
        if (i == q->head) return 0;
        for (; i != q->tail; --i) q->ring[i & 7U] = q->ring[(i - 1U) & 7U];
        ++q->tail;
    }
    q->ring[q->head++ & 7U] = (KEY_REPORT){id, bits, 0};
    return 1;
}

static inline void queue_system_locked(KEY_QUEUE *q, uint8_t bits, int pulse) {
    if (bits == SHENG_SYSTEM_WAKE) {
        /* Never replay an unread sleep when HID resumes after a wake. */
        for (uint32_t i = q->tail; i != q->head; ++i) {
            KEY_REPORT *pkt = &q->ring[i & 7U];
            if (pkt->id == 2U && pkt->bits == SHENG_SYSTEM_SLEEP) pkt->bits = 0;
        }
    }
    queue_report_locked(q, 2U, bits);
    if (pulse) queue_report_locked(q, 2U, 0);
}

/* Suppress release only for a press whose down was withheld. Preserve any
 * already-hidden volume until its own release, even across a reconnect. */
static inline void keys_invalidate(CHORD_STATE *s) {
    __atomic_fetch_add(&s->generation, 1U, __ATOMIC_RELEASE);
    if (s->deferred) s->cancelled = 1;
    s->deferred = s->consumed = 0;
    KEY_QUEUE *q = &s->queue;
    uint32_t dst = q->tail;
    for (uint32_t i = q->tail; i != q->head; ++i) {
        KEY_REPORT pkt = q->ring[i & 7U];
        if (pkt.deferred) {
            /* If down was already read, its unmarked up must still drain. */
            ++i;
        } else if (pkt.id != CHORD_REPORT) {
            q->ring[dst++ & 7U] = pkt;
        }
    }
    q->head = dst;
}

static inline uint32_t chord_mask(CHORD_STATE *s, uint64_t now_ms) {
    if (s->mask && now_ms - s->renewed_ms >= CHORD_TIMEOUT_MS) {
        keys_invalidate(s);
        s->mask = 0;
    }
    return s->mask;
}

static inline void keys_set_mask(CHORD_STATE *s, uint32_t mask, uint64_t now_ms) {
    /* Check expiry before overwriting the timestamp, even for the same mask. */
    uint32_t old = chord_mask(s, now_ms);
    if (!s->display_registered) mask = 0;
    if (old != mask) keys_invalidate(s);
    s->mask = mask;
    s->renewed_ms = now_ms;
}

static inline void keys_suspend(CHORD_STATE *s, uint32_t reason, int entering) {
    if (entering) {
        s->suspended |= reason;
        keys_invalidate(s);
    } else {
        s->suspended &= ~reason;
    }
}

#define KEYS_DISPLAY_OFF 1U
#define KEYS_DEVICE_SLEEP 2U
#define KEYS_SYSTEM_SLEEP 4U

static inline void keys_stop_session(CHORD_STATE *s) {
    keys_invalidate(s);
    s->display_registered = s->mask = 0;
    s->queue.tail = s->queue.head;
}

static inline void keys_start_session(CHORD_STATE *s, KEY_SAMPLE sample) {
    s->last_mask = keys_merge_sample(s->last_mask, sample);
    s->deferred = s->consumed = 0;
    s->hidden_volume &= s->last_mask;
    /* A key held through PnP restart has no corresponding down in this session. */
    s->cancelled = !(sample.valid_mask & MASK_POWER) || (s->last_mask & MASK_POWER);
    s->mask = s->display_registered = s->suspended = 0;
    s->queue.head = s->queue.tail = 0;
    __atomic_fetch_add(&s->generation, 1U, __ATOMIC_RELEASE);
}

/* Only a fresh, screen-on System Power press can start deferral. */
static inline void keys_transition(CHORD_STATE *s, uint32_t cur, uint32_t enabled, uint8_t power) {
    KEY_QUEUE *q = &s->queue;
    uint32_t prev = s->last_mask;
    uint32_t old_volume = prev & MASK_VOLUME & ~s->hidden_volume;
    s->last_mask = cur;
    s->hidden_volume &= cur;
    if ((cur & MASK_POWER) && !(prev & MASK_POWER) && !s->cancelled) {
        s->deferred = power == SHENG_SYSTEM_POWER && enabled && !(prev & MASK_VOLUME);
        if (!s->deferred) queue_system_locked(q, power, 0);
    }
    if (s->deferred && (cur & MASK_POWER)) {
        uint32_t pressed = cur & ~prev & MASK_VOLUME;
        /* Two keys down, even on successive edges, are native. Once the
         * chord fires, suppress further mapped taps for this Power hold. */
        if ((cur & MASK_VOLUME) != MASK_VOLUME && (pressed & enabled)) {
            if (!s->consumed && queue_report_locked(q, CHORD_REPORT, (uint8_t)pressed))
                s->consumed = 1;
            if (s->consumed) s->hidden_volume |= pressed;
        }
    }
    if ((prev & MASK_POWER) && !(cur & MASK_POWER)) {
        if (s->deferred && !s->consumed) {
            queue_system_locked(q, SHENG_SYSTEM_POWER, 1);
            q->ring[(q->head - 2U) & 7U].deferred = 1;
        } else if (!s->deferred && !s->cancelled) {
            queue_report_locked(q, 2U, 0);
        }
        s->deferred = s->consumed = 0;
    }
    uint32_t volume = cur & MASK_VOLUME & ~s->hidden_volume;
    if (volume != old_volume) queue_report_locked(q, 1U, (uint8_t)volume);
}

/* The worker may have dropped pending_lock for SPMI I/O while a listener
 * changed. A stale sample can still report native keys, never a new chord. */
static inline int keys_process_sample(CHORD_STATE *s, SHENGKEYS_HALL *hall,
                                      KEY_SAMPLE sample, uint32_t latched,
                                      int off, int cancelled, uint32_t generation,
                                      uint64_t now_ms) {
    uint32_t prev = s->last_mask;
    uint32_t cur = keys_merge_sample(prev, sample);
    latched &= sample.valid_mask;
    off |= (s->suspended & KEYS_DISPLAY_OFF) != 0;
    if (off && s->deferred) keys_invalidate(s);
    uint32_t enabled = chord_mask(s, now_ms);
    if (off || s->suspended || !s->display_registered || generation != s->generation)
        enabled = 0;
    uint8_t power = SHENG_SYSTEM_POWER;
    /* A short Power tap without a sampled press cannot establish overlap. */
    if (!(prev & MASK_POWER) && ((cur | latched) & MASK_POWER) && !s->cancelled) {
        cancelled |= hall->deadline_ms != 0;
        power = shengkeys_hall_power(hall, off, cancelled);
        if (!(cur & MASK_POWER)) queue_system_locked(&s->queue, power, 1);
    }
    keys_transition(s, cur, enabled, power);
    uint32_t taps = latched & ~cur & MASK_VOLUME;
    if (cur == prev && taps) {
        /* Process simultaneous latched taps as one native volume report. */
        keys_transition(s, cur | taps, enabled, power);
        keys_transition(s, cur, enabled, power);
    }
    if ((sample.valid_mask & MASK_POWER) && !(cur & MASK_POWER)) s->cancelled = 0;
    return cancelled;
}
