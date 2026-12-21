#pragma once
#include "shengkeys_hall.h"

#define MASK_VOL_UP   1U
#define MASK_VOL_DOWN 2U
#define MASK_VOLUME   3U
#define MASK_POWER    4U

/* Vendor page FF58, usage 1. The listener renews its mask every 3 s. */
#define CHORD_REPORT 3U
#define CHORD_GRACE_MS 150ULL
#define POWER_ECHO_MS 50ULL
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
    uint64_t renewed_ms, volume_ms, power_up_ms;
    uint32_t recent_volume, power_up_seen, missed_volume;
    const char *decision; /* Last Power decision, for PASSIVE_LEVEL tracing. */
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
    s->recent_volume = 0;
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
    s->recent_volume = s->power_up_seen = s->missed_volume = 0;
    s->decision = 0;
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
static inline void keys_transition(CHORD_STATE *s, uint32_t cur, uint32_t enabled,
                                   uint8_t power, uint32_t early) {
    KEY_QUEUE *q = &s->queue;
    uint32_t prev = s->last_mask;
    uint32_t old_volume = prev & MASK_VOLUME & ~s->hidden_volume;
    s->last_mask = cur;
    s->hidden_volume &= cur;
    if ((cur & MASK_POWER) && !(prev & MASK_POWER) && !s->cancelled) {
        s->deferred = power == SHENG_SYSTEM_POWER && enabled && (!(prev & MASK_VOLUME) || early);
        if (!s->deferred) {
            if (power == SHENG_SYSTEM_WAKE) s->decision = "wake";
            else if (enabled) s->decision = "native-volume-held";
            queue_system_locked(q, power, 0);
        } else s->decision = "defer";
    }
    if (s->deferred && (cur & MASK_POWER)) {
        uint32_t pressed = (cur & ~prev & MASK_VOLUME) | early;
        /* Two keys down, even on successive edges, are native. Once the
         * chord fires, suppress further mapped taps for this Power hold. */
        if ((cur & MASK_VOLUME) != MASK_VOLUME && (pressed & enabled)) {
            if (!s->consumed) {
                /* Volume-first needs a slot to balance its native down, too. */
                if ((!early || q->head - q->tail < 5U) &&
                    queue_report_locked(q, CHORD_REPORT, (uint8_t)pressed)) {
                    s->consumed = 1;
                    s->decision = early ? "fire-volume-first" : "fire";
                } else {
                    /* An overloaded reader must not turn a mapped shortcut
                     * into a lock. Leave Volume native and cancel Power. */
                    s->decision = "cancel-queue-full";
                    s->deferred = 0;
                    s->cancelled = 1;
                }
            }
            if (s->consumed) s->hidden_volume |= pressed;
        }
    }
    if ((prev & MASK_POWER) && !(cur & MASK_POWER)) {
        if (s->deferred && !s->consumed && s->missed_volume) {
            s->decision = "cancel-read-failed";
        } else if (s->deferred && !s->consumed) {
            s->decision = "native-release";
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
    uint32_t unread = latched & ~sample.valid_mask;
    latched &= sample.valid_mask;
    s->decision = 0;
    off |= (s->suspended & KEYS_DISPLAY_OFF) != 0;
    if (off && s->deferred) keys_invalidate(s);
    uint32_t enabled = chord_mask(s, now_ms);
    int stale = generation != s->generation;
    if (off || s->suspended || !s->display_registered || stale) enabled = 0;

    /* A held bit merged from a failed PON read does not prove overlap.
     * Do not inject a shortcut or replay Power for that ambiguous pair. */
    if (s->deferred && !(sample.valid_mask & MASK_POWER) &&
        ((cur | latched) & ~prev & enabled)) {
        s->missed_volume = 1;
        s->decision = "read-failed";
        enabled = 0;
    }

    /* A second ISR can publish the release while the first worker is
     * already sampling it. Never turn that trailing edge into a new tap.
     * A real sampled down (including wake) always wins. */
    uint32_t taps = latched & ~prev & ~cur;
    if ((taps & MASK_POWER) && !off && s->power_up_seen &&
        now_ms - s->power_up_ms <= POWER_ECHO_MS) {
        taps &= ~MASK_POWER;
        s->decision = "release-echo";
    }
    uint32_t down = cur | taps;
    uint32_t volume = down & MASK_VOLUME;
    uint32_t early = 0;
    uint8_t power = SHENG_SYSTEM_POWER;
    if (!(prev & MASK_POWER) && (down & MASK_POWER)) {
        if (s->cancelled) s->decision = "cancel-held";
        else {
            cancelled |= hall->deadline_ms != 0;
            power = shengkeys_hall_power(hall, off, cancelled);
            if (!enabled)
                s->decision = !s->display_registered ? "native-no-display" :
                              s->suspended ? "native-suspended" :
                              stale ? "native-generation" : "native-no-lease";
            /* Do not promote a stale or dual Volume level to a shortcut. */
            if (volume && volume == s->recent_volume && (volume & enabled) &&
                (volume & sample.valid_mask) && now_ms - s->volume_ms <= CHORD_GRACE_MS)
                early = volume;
        }
    }
    if ((prev | down) & MASK_POWER || volume != (cur & MASK_VOLUME) ||
        !(volume & enabled) || volume == MASK_VOLUME) {
        s->recent_volume = 0;
    } else if (!(prev & MASK_VOLUME) && (sample.valid_mask & MASK_POWER)) {
        s->recent_volume = volume;
        s->volume_ms = now_ms;
    }

    /* After repeated read failures a mapped IRQ is evidence against a
     * standalone Power press, but insufficient to inject a shortcut. */
    if (!(prev & MASK_POWER)) s->missed_volume = 0;
    if ((s->deferred || (down & MASK_POWER)) && (unread & enabled & ~prev))
        s->missed_volume = 1;

    /* Fold completed taps into the same batch as live edges. In particular
     * a latched Volume tap must be offered BEFORE releasing deferred Power.
     * A release of a previously sampled Volume is never a new tap. */
    if (s->deferred && !(cur & MASK_POWER) && ((latched | cur) & ~prev & MASK_VOLUME))
        down |= MASK_POWER;
    keys_transition(s, down, enabled, power, early);
    if (down != cur) keys_transition(s, cur, enabled, power, 0);
    if ((sample.valid_mask & MASK_POWER) && !(cur & MASK_POWER)) {
        if ((prev | down) & MASK_POWER) {
            s->power_up_seen = 1;
            s->power_up_ms = now_ms;
        }
        if (s->cancelled && !s->decision) s->decision = "cancel-release";
        s->cancelled = 0;
    }
    return cancelled;
}
