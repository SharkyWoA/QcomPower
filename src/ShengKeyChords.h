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

#define KEY_QUEUE_SIZE 16U
#define KEY_QUEUE_MASK (KEY_QUEUE_SIZE - 1U)

typedef struct {
    KEY_REPORT ring[KEY_QUEUE_SIZE];
    uint32_t head, tail, delivered_volume;
} KEY_QUEUE;

typedef struct {
    uint32_t last_mask;
    uint32_t deferred, consumed, cancelled, hidden_volume;
    uint32_t generation; /* Also read atomically at DIRQL by the Power ISR. */
    uint32_t mask;
    uint64_t renewed_ms, volume_due_ms, power_up_ms, hidden_up_ms;
    uint32_t pending_volume, hidden_up, power_up_seen, missed_volume;
    const char *decision; /* Last Power decision, for PASSIVE_LEVEL tracing. */
    uint32_t display_registered, suspended;
    KEY_QUEUE queue;
} CHORD_STATE;

/* All state and queue operations run under pending_lock. Reserve two slots
 * for system down/up. Keep the six-report chord limit so even a backlog
 * of vendor events leaves room for native Volume taps and releases. */
static inline int queue_report_locked(KEY_QUEUE *q, uint8_t id, uint8_t bits) {
    uint32_t count = q->head - q->tail;
    if (id == CHORD_REPORT && count >= 6U) return 0;
    if (count == KEY_QUEUE_SIZE || (id == 1U && count >= KEY_QUEUE_SIZE - 2U)) {
        /* Keep the latest Volume level (including up) and every committed
         * chord. At saturation replace an older, superseded Volume level
         * or the oldest system report. Never combine a new tap's two edges. */
        uint32_t i = q->head, volume = q->head;
        for (uint32_t j = q->tail; j != q->head; ++j) {
            uint8_t queued = q->ring[j & KEY_QUEUE_MASK].id;
            if (queued == 2U && i == q->head) i = j;
            if (id == 1U && queued == 1U) {
                if (volume != q->head) {
                    i = volume;
                    break;
                }
                volume = j;
            }
        }
        if (i == q->head) return 0;
        for (; i != q->tail; --i) q->ring[i & KEY_QUEUE_MASK] = q->ring[(i - 1U) & KEY_QUEUE_MASK];
        ++q->tail;
    }
    q->ring[q->head++ & KEY_QUEUE_MASK] = (KEY_REPORT){id, bits, 0};
    return 1;
}

static inline KEY_REPORT keys_take_report(KEY_QUEUE *q) {
    KEY_REPORT pkt = q->ring[q->tail++ & KEY_QUEUE_MASK];
    if (pkt.id == 1U) q->delivered_volume = pkt.bits;
    return pkt;
}

static inline void queue_system_locked(KEY_QUEUE *q, uint8_t bits, int pulse) {
    if (bits == SHENG_SYSTEM_WAKE) {
        /* Never replay an unread sleep when HID resumes after a wake. */
        for (uint32_t i = q->tail; i != q->head; ++i) {
            KEY_REPORT *pkt = &q->ring[i & KEY_QUEUE_MASK];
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
    s->hidden_volume |= s->pending_volume;
    s->pending_volume = 0;
    if (s->deferred) s->cancelled = 1;
    s->deferred = s->consumed = 0;
    KEY_QUEUE *q = &s->queue;
    uint32_t dst = q->tail;
    for (uint32_t i = q->tail; i != q->head; ++i) {
        KEY_REPORT pkt = q->ring[i & KEY_QUEUE_MASK];
        if (pkt.deferred) {
            /* If down was already read, its unmarked up must still drain. */
            ++i;
        } else if (pkt.id != CHORD_REPORT) {
            q->ring[dst++ & KEY_QUEUE_MASK] = pkt;
        }
    }
    q->head = dst;
}

/* The pending bit is a physical hold with no report in the HID queue. */
static inline void keys_flush_volume(CHORD_STATE *s) {
    if (s->pending_volume) {
        queue_report_locked(&s->queue, 1U, (uint8_t)s->pending_volume);
        s->pending_volume = 0;
    }
}

static inline uint32_t chord_mask(CHORD_STATE *s, uint64_t now_ms) {
    if (s->mask && now_ms - s->renewed_ms >= CHORD_TIMEOUT_MS) {
        keys_flush_volume(s);
        keys_invalidate(s);
        s->mask = 0;
    }
    return s->mask;
}

static inline void keys_set_mask(CHORD_STATE *s, uint32_t mask, uint64_t now_ms) {
    /* Check expiry before overwriting the timestamp, even for the same mask. */
    uint32_t old = chord_mask(s, now_ms);
    if (!s->display_registered) mask = 0;
    if (old != mask) {
        keys_flush_volume(s);
        keys_invalidate(s);
    }
    s->mask = mask;
    s->renewed_ms = now_ms;
}

/* Called under pending_lock. The worker signals the watchdog when it
 * finishes sampling, so a pending IRQ can win without a zero-timeout loop. */
static inline uint64_t keys_volume_tick(CHORD_STATE *s, uint64_t now_ms, int sampling) {
    if (!s->pending_volume) return 0;
    if (!chord_mask(s, now_ms)) return 0;
    uint64_t expiry = s->renewed_ms + CHORD_TIMEOUT_MS;
    if (now_ms < s->volume_due_ms)
        return expiry < s->volume_due_ms ? expiry : s->volume_due_ms;
    if (sampling) return expiry;
    keys_flush_volume(s);
    return 0;
}

/* Drop unread native levels on sleep, but balance a down HID already read.
 * Hide the held level through resume until its physical release. */
static inline void keys_sleep(CHORD_STATE *s) {
    keys_invalidate(s);
    s->hidden_volume |= s->last_mask & MASK_VOLUME;
    KEY_QUEUE *q = &s->queue;
    uint32_t dst = q->tail;
    for (uint32_t i = q->tail; i != q->head; ++i) {
        KEY_REPORT pkt = q->ring[i & KEY_QUEUE_MASK];
        if (pkt.id != 1U) q->ring[dst++ & KEY_QUEUE_MASK] = pkt;
    }
    q->head = dst;
    if (q->delivered_volume) queue_report_locked(q, 1U, 0);
}

static inline void keys_suspend(CHORD_STATE *s, uint32_t reason, int entering) {
    if (entering) {
        s->suspended |= reason;
        keys_sleep(s);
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
    s->pending_volume = s->hidden_up = s->power_up_seen = s->missed_volume = 0;
    s->decision = 0;
    s->last_mask = keys_merge_sample(s->last_mask, sample);
    s->deferred = s->consumed = 0;
    s->hidden_volume &= s->last_mask;
    /* A key held through PnP restart has no corresponding down in this session. */
    s->cancelled = !(sample.valid_mask & MASK_POWER) || (s->last_mask & MASK_POWER);
    s->mask = s->display_registered = s->suspended = 0;
    s->queue.head = s->queue.tail = s->queue.delivered_volume = 0;
    __atomic_fetch_add(&s->generation, 1U, __ATOMIC_RELEASE);
}

/* Only a fresh, screen-on System Power press can start deferral. */
static inline void keys_transition(CHORD_STATE *s, uint32_t cur, uint32_t enabled,
                                   uint8_t power, uint32_t early) {
    KEY_QUEUE *q = &s->queue;
    uint32_t prev = s->last_mask;
    uint32_t old_volume = prev & MASK_VOLUME & ~(s->hidden_volume | s->pending_volume | early);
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
                if (queue_report_locked(q, CHORD_REPORT, (uint8_t)pressed)) {
                    s->consumed = 1;
                    s->decision = early ? "fire-volume-first" : "fire";
                } else {
                    /* Backpressure must not turn a shortcut into a lock
                     * or a native Volume step. */
                    s->hidden_volume |= pressed;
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
            q->ring[(q->head - 2U) & KEY_QUEUE_MASK].deferred = 1;
        } else if (!s->deferred && !s->cancelled) {
            queue_report_locked(q, 2U, 0);
        }
        s->deferred = s->consumed = 0;
    }
    uint32_t volume = cur & MASK_VOLUME & ~(s->hidden_volume | s->pending_volume);
    if (volume != old_volume) queue_report_locked(q, 1U, (uint8_t)volume);
}

/* The worker may have dropped pending_lock for SPMI I/O while a listener
 * changed. A stale sample can still report native keys, never a new chord. */
static inline int keys_process_sample_at(CHORD_STATE *s, SHENGKEYS_HALL *hall,
                                         KEY_SAMPLE sample, uint32_t latched,
                                         int off, int cancelled, uint32_t generation,
                                         uint64_t now_ms, uint64_t power_irq_ms) {
    uint32_t prev = s->last_mask;
    uint32_t cur = keys_merge_sample(prev, sample);
    uint32_t unread = latched & ~sample.valid_mask;
    latched &= sample.valid_mask;
    s->decision = 0;
    off |= (s->suspended & KEYS_DISPLAY_OFF) != 0;
    if (off && (s->deferred || s->pending_volume)) keys_sleep(s);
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
    /* A trailing Volume release IRQ after a hidden chord is not a tap.
     * Only suppress an unsampled edge, never a fresh live down. */
    if (now_ms - s->hidden_up_ms <= POWER_ECHO_MS) taps &= ~s->hidden_up;
    s->hidden_up &= ~latched & ~cur;
    uint32_t released = s->hidden_volume & ~cur & ~latched;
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
            uint64_t edge = power_irq_ms ? power_irq_ms : now_ms;
            if (power == SHENG_SYSTEM_POWER && volume && volume == s->pending_volume &&
                (volume & enabled) && (volume & sample.valid_mask) && edge <= s->volume_due_ms)
                early = volume;
        }
    }
    if (unread & s->pending_volume) {
        /* An acknowledged edge with no level may be the only release.
         * Never let the watchdog repeat a stale merged down indefinitely. */
        s->hidden_volume |= s->pending_volume;
        s->pending_volume = 0;
    }
    if (s->pending_volume) {
        if (early || volume == MASK_VOLUME) {
            /* A chord hides both edges. Dual Volume reports both bits together. */
            s->pending_volume = 0;
        } else if (volume != s->pending_volume || (down & MASK_POWER) ||
                   !(volume & enabled)) {
            /* On release the following transition supplies the matching up. */
            keys_flush_volume(s);
        }
    }
    /* Repeated held samples neither extend nor expire the timer. The
     * watchdog checks for newer IRQs before committing a held level. */
    if (!(prev & MASK_VOLUME) && !((prev | down) & MASK_POWER) &&
        (sample.valid_mask & MASK_POWER) && (volume & enabled) &&
        volume != MASK_VOLUME && volume == (cur & MASK_VOLUME)) {
        s->pending_volume = volume;
        s->volume_due_ms = now_ms + CHORD_GRACE_MS;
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
    if (down != cur) {
        released |= s->hidden_volume & ~cur;
        keys_transition(s, cur, enabled, power, 0);
    }
    if (released) {
        s->hidden_up = released;
        s->hidden_up_ms = now_ms;
    }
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

static inline int keys_process_sample(CHORD_STATE *s, SHENGKEYS_HALL *hall,
                                      KEY_SAMPLE sample, uint32_t latched,
                                      int off, int cancelled, uint32_t generation,
                                      uint64_t now_ms) {
    return keys_process_sample_at(s, hall, sample, latched, off, cancelled, generation, now_ms, 0);
}
