#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/ShengKeyChords.h"

enum { UP = MASK_VOL_UP, DOWN = MASK_VOL_DOWN, BOTH = MASK_VOLUME, P = MASK_POWER, ALL = P | BOTH };

static CHORD_STATE listener(unsigned mask) {
    CHORD_STATE s = {0};
    keys_start_session(&s, (KEY_SAMPLE){0, ALL});
    s.display_registered = 1;
    keys_set_mask(&s, mask, 1000);
    return s;
}

static void sample(CHORD_STATE *s, unsigned cur, unsigned valid, unsigned latched, uint64_t now) {
    SHENGKEYS_HALL hall = {0};
    keys_process_sample(s, &hall, (KEY_SAMPLE){cur, valid}, latched, 0, 0, s->generation, now);
}

static void press(CHORD_STATE *s, unsigned cur) {
    sample(s, cur, ALL, 0, s->renewed_ms + 1);
}

static void quiet(const CHORD_STATE *s) {
    assert(s->queue.head == s->queue.tail);
}

static void expect(CHORD_STATE *s, unsigned id, unsigned bits) {
    KEY_QUEUE *q = &s->queue;
    assert(q->tail != q->head);
    KEY_REPORT pkt = keys_take_report(q);
    assert(pkt.id == id && pkt.bits == bits);
}

static void test_native(void) {
    for (unsigned prev = 0; prev <= ALL; ++prev) {
        for (unsigned cur = 0; cur <= ALL; ++cur) {
            CHORD_STATE s = listener(0);
            s.last_mask = prev;
            press(&s, cur);
            if ((cur ^ prev) & P) expect(&s, 2, cur & P ? SHENG_SYSTEM_POWER : 0);
            if ((cur ^ prev) & BOTH) expect(&s, 1, cur & BOTH);
            quiet(&s);
        }
    }
    /* Failed PoRegisterPowerSettingCallback leaves the listener disabled. */
    CHORD_STATE s = {0};
    keys_set_mask(&s, BOTH, 1000);
    assert(!chord_mask(&s, 1001));
    press(&s, P | UP);
    expect(&s, 2, SHENG_SYSTEM_POWER);
    expect(&s, 1, UP);
    press(&s, 0);
    expect(&s, 2, 0);
    expect(&s, 1, 0);
    quiet(&s);
}

static void test_single_fire(void) {
    for (unsigned v = UP; v <= DOWN; ++v) {
        CHORD_STATE s = listener(BOTH);
        press(&s, P);
        quiet(&s);
        press(&s, P | v);
        expect(&s, CHORD_REPORT, v);
        press(&s, P | v);
        press(&s, P);
        press(&s, P | v);
        press(&s, P);
        sample(&s, P, ALL, BOTH ^ v, 1010);
        press(&s, P | (BOTH ^ v));
        press(&s, BOTH ^ v);
        press(&s, 0);
        quiet(&s);
        press(&s, P | v);
        expect(&s, CHORD_REPORT, v);
        press(&s, P);
        press(&s, 0);
        quiet(&s);
        /* A volume hold outside the grace window stays native. */
        sample(&s, v, ALL, v, 1010);
        sample(&s, P | v, ALL, P, 1161);
        press(&s, 0);
        expect(&s, 1, v);
        expect(&s, 2, SHENG_SYSTEM_POWER);
        expect(&s, 2, 0);
        expect(&s, 1, 0);
        quiet(&s);
        keys_set_mask(&s, BOTH ^ v, 1100);
        press(&s, P | v);
        expect(&s, 1, v);
        press(&s, 0);
        expect(&s, 2, SHENG_SYSTEM_POWER);
        expect(&s, 2, 0);
        expect(&s, 1, 0);
        quiet(&s);
    }
}

static void test_dual(void) {
    for (unsigned mask = UP; mask <= BOTH; ++mask) {
        CHORD_STATE s = listener(mask);
        press(&s, P);
        press(&s, ALL);
        expect(&s, 1, BOTH);
        press(&s, P | UP);
        expect(&s, 1, UP);
        press(&s, ALL);
        expect(&s, 1, BOTH);
        press(&s, P);
        expect(&s, 1, 0);
        sample(&s, P, ALL, BOTH, 1010);
        expect(&s, 1, BOTH);
        expect(&s, 1, 0);
        assert(!s.consumed && !s.hidden_volume);
        press(&s, 0);
        expect(&s, 2, SHENG_SYSTEM_POWER);
        expect(&s, 2, 0);
        quiet(&s);
    }
}

static void test_wake_priority(void) {
    for (int mode = 0; mode < 4; ++mode) {
        CHORD_STATE s = listener(BOTH);
        SHENGKEYS_HALL h = {0};
        h.effective_lid_closed = mode == 1;
        h.deadline_ms = mode == 2 ? 2000 : 0;
        keys_process_sample(&s, &h, (KEY_SAMPLE){P, ALL}, P, mode == 0, mode == 3,
                            s.generation, 1001);
        expect(&s, 2, SHENG_SYSTEM_WAKE);
        assert(!s.deferred && !h.effective_lid_closed && !h.deadline_ms);
        press(&s, P | DOWN);
        expect(&s, 1, DOWN);
        press(&s, 0);
        expect(&s, 2, 0);
        expect(&s, 1, 0);
        quiet(&s);
    }
    CHORD_STATE s = listener(BOTH);
    sample(&s, 0, ALL, P, 1002);
    expect(&s, 2, SHENG_SYSTEM_POWER);
    expect(&s, 2, 0);
    queue_system_locked(&s.queue, SHENG_SYSTEM_SLEEP, 1);
    queue_system_locked(&s.queue, SHENG_SYSTEM_WAKE, 1);
    expect(&s, 2, 0);
    expect(&s, 2, 0);
    expect(&s, 2, SHENG_SYSTEM_WAKE);
    expect(&s, 2, 0);
    quiet(&s);
}

static void test_queue(void) {
    CHORD_STATE s = listener(BOTH);
    KEY_QUEUE *q = &s.queue;
    q->head = q->tail = UINT32_MAX - 2U;
    for (int i = 0; i < 6; ++i) assert(queue_report_locked(q, 1, i & 1));
    assert(!queue_report_locked(q, CHORD_REPORT, UP));
    press(&s, P | UP);
    assert(s.cancelled && !s.consumed && s.hidden_volume == UP);
    assert(q->head - q->tail == 6);
    press(&s, 0);
    assert(q->head - q->tail == 6);
    for (int i = 0; i < 6; ++i) expect(&s, 1, i & 1);
    quiet(&s);
    for (int i = 0; i < 5; ++i) assert(queue_report_locked(q, CHORD_REPORT, DOWN));
    press(&s, P | UP);
    assert(s.consumed && s.hidden_volume == UP);
    for (int i = 0; i < 7; ++i) queue_system_locked(q, SHENG_SYSTEM_WAKE, 1);
    for (int i = 0; i < 5; ++i) expect(&s, CHORD_REPORT, DOWN);
    expect(&s, CHORD_REPORT, UP);
    for (int i = 0; i < 5; ++i) {
        expect(&s, 2, SHENG_SYSTEM_WAKE);
        expect(&s, 2, 0);
    }
    quiet(&s);

    /* Volume-first needs just the sixth slot. A subsequent tap still
     * fits behind six unread shortcuts, in order, before system wake. */
    s = listener(BOTH);
    for (int i = 0; i < 5; ++i) assert(queue_report_locked(q, CHORD_REPORT, DOWN));
    press(&s, UP);
    press(&s, UP | P);
    press(&s, 0);
    press(&s, DOWN);
    press(&s, 0);
    queue_system_locked(q, SHENG_SYSTEM_WAKE, 1);
    for (int i = 0; i < 5; ++i) expect(&s, CHORD_REPORT, DOWN);
    expect(&s, CHORD_REPORT, UP);
    expect(&s, 1, DOWN);
    expect(&s, 1, 0);
    expect(&s, 2, SHENG_SYSTEM_WAKE);
    expect(&s, 2, 0);
    quiet(&s);

    s = listener(0);
    press(&s, UP);
    expect(&s, 1, UP);
    for (int i = 0; i < 10; ++i) queue_system_locked(q, SHENG_SYSTEM_WAKE, 1);
    press(&s, 0);
    for (int i = 0; i < 10; ++i) queue_system_locked(q, SHENG_SYSTEM_WAKE, 1);
    while (q->tail != q->head) keys_take_report(q);
    assert(!q->delivered_volume);

    s = listener(BOTH);
    for (int i = 0; i < 8; ++i) queue_system_locked(q, SHENG_SYSTEM_WAKE, 1);
    press(&s, DOWN);
    press(&s, 0);
    assert(q->head - q->tail == KEY_QUEUE_SIZE);
    for (int i = 0; i < 7; ++i) {
        expect(&s, 2, SHENG_SYSTEM_WAKE);
        expect(&s, 2, 0);
    }
    expect(&s, 1, DOWN);
    expect(&s, 1, 0);
    quiet(&s);
}

static void test_cancel(void) {
    for (unsigned reason = KEYS_DISPLAY_OFF; reason <= KEYS_SYSTEM_SLEEP; reason <<= 1) {
        CHORD_STATE s = listener(BOTH);
        press(&s, P);
        keys_suspend(&s, reason, 1);
        press(&s, 0);
        quiet(&s);
        keys_suspend(&s, reason, 0);
        press(&s, P);
        keys_suspend(&s, reason, 1);
        keys_suspend(&s, reason, 0);
        press(&s, P | UP);
        press(&s, 0);
        expect(&s, 1, UP);
        expect(&s, 1, 0);
        quiet(&s);
        /* Backlogged chord and deferred pulse are stale. Native wake stays. */
        press(&s, P | UP);
        press(&s, 0);
        queue_system_locked(&s.queue, SHENG_SYSTEM_WAKE, 1);
        press(&s, P);
        press(&s, 0);
        keys_suspend(&s, reason, 1);
        expect(&s, 2, SHENG_SYSTEM_WAKE);
        expect(&s, 2, 0);
        quiet(&s);
        keys_suspend(&s, reason, 0);
        press(&s, P);
        press(&s, 0);
        expect(&s, 2, SHENG_SYSTEM_POWER);
        keys_suspend(&s, reason, 1);
        expect(&s, 2, 0); /* Balance an already delivered down. */
        quiet(&s);
    }
    CHORD_STATE s = listener(BOTH);
    press(&s, P);
    keys_stop_session(&s);
    assert(!s.mask && !s.deferred && s.cancelled);
    keys_start_session(&s, (KEY_SAMPLE){P, ALL});
    assert(!s.mask && !s.display_registered);
    s.display_registered = 1;
    keys_set_mask(&s, BOTH, 2000);
    press(&s, P | DOWN);
    press(&s, 0);
    expect(&s, 1, DOWN);
    expect(&s, 1, 0);
    quiet(&s);
    press(&s, P | UP);
    keys_stop_session(&s);
    quiet(&s);
    keys_start_session(&s, (KEY_SAMPLE){0, 0});
    press(&s, 0);
    quiet(&s);

    /* Off at the release IRQ, even if the display has already resumed. */
    s = listener(BOTH);
    SHENGKEYS_HALL h = {0};
    press(&s, P);
    keys_process_sample(&s, &h, (KEY_SAMPLE){0, ALL}, P, 1, 0, s.generation, 1002);
    quiet(&s);
    keys_suspend(&s, KEYS_DISPLAY_OFF, 1);
    keys_suspend(&s, KEYS_DEVICE_SLEEP, 1);
    keys_suspend(&s, KEYS_DEVICE_SLEEP, 0);
    press(&s, P);
    expect(&s, 2, SHENG_SYSTEM_WAKE);
    keys_suspend(&s, KEYS_DISPLAY_OFF, 0);
    press(&s, 0);
    expect(&s, 2, 0);
    quiet(&s);
}

static void test_lease(void) {
    CHORD_STATE s = listener(BOTH);
    press(&s, P);
    assert(chord_mask(&s, 12999) == BOTH && !chord_mask(&s, 13000));
    sample(&s, 0, ALL, 0, 13001);
    quiet(&s);
    for (unsigned mode = 0; mode < 3; ++mode) {
        s = listener(BOTH);
        press(&s, P);
        unsigned gen = s.generation;
        if (mode == 0) keys_set_mask(&s, 0, 3000);
        if (mode == 1) keys_set_mask(&s, UP, 3000);
        keys_set_mask(&s, BOTH, mode == 2 ? 13000 : 4000);
        assert(s.generation != gen && !s.deferred);
        press(&s, P | DOWN);
        press(&s, 0);
        expect(&s, 1, DOWN);
        expect(&s, 1, 0);
        quiet(&s);
        press(&s, P);
        keys_set_mask(&s, BOTH, 15000);
        sample(&s, P, ALL, UP, 15001);
        expect(&s, CHORD_REPORT, UP);
        press(&s, 0);
        quiet(&s);
    }
    s = listener(BOTH);
    press(&s, P | UP);
    assert(!chord_mask(&s, 13000));
    keys_set_mask(&s, BOTH, 14000);
    press(&s, P | UP);
    press(&s, 0);
    quiet(&s);
    /* Listener changed after ISR but before the worker sampled the keys. */
    SHENGKEYS_HALL h = {0};
    unsigned gen = s.generation;
    keys_set_mask(&s, UP, 14002);
    keys_process_sample(&s, &h, (KEY_SAMPLE){P | UP, ALL}, P, 0, 0, gen, 14003);
    expect(&s, 2, SHENG_SYSTEM_POWER);
    expect(&s, 1, UP);
    quiet(&s);
}

static void test_failed_reads(void) {
    CHORD_STATE s = listener(BOTH);
    sample(&s, P, ALL, P, 1001);
    sample(&s, P, P | DOWN, UP, 1010);
    sample(&s, 0, ALL, P, 1020);
    quiet(&s); /* Unread mapped Volume must neither inject nor lock. */
    sample(&s, P, ALL, P, 1050);
    sample(&s, UP, UP, UP, 1060); /* No confirmed Power level. */
    sample(&s, 0, ALL, P, 1070);
    expect(&s, 1, UP);
    expect(&s, 1, 0);
    quiet(&s);
    sample(&s, P, ALL, P, 1100);
    sample(&s, 0, ALL, P, 1150);
    expect(&s, 2, SHENG_SYSTEM_POWER);
    expect(&s, 2, 0);
    keys_start_session(&s, (KEY_SAMPLE){0, UP});
    sample(&s, 0, UP, P, 1001);
    press(&s, P);
    press(&s, 0);
    quiet(&s);
    s = listener(BOTH);
    press(&s, P);
    sample(&s, 0, UP, P | DOWN, 1010);
    assert(s.last_mask == P && s.deferred);
    quiet(&s);
    press(&s, P | UP);
    expect(&s, CHORD_REPORT, UP);
    sample(&s, P, P | DOWN, UP, 1020);
    assert(s.last_mask == (P | UP) && s.hidden_volume == UP);
    sample(&s, 0, 0, ALL, 1030);
    press(&s, 0);
    quiet(&s);
    sample(&s, 0, 0, ALL, 1040);
    quiet(&s);
    press(&s, DOWN);
    quiet(&s);
    sample(&s, UP, UP, 0, 1050);
    expect(&s, 1, BOTH);
    sample(&s, 0, P | DOWN, 0, 1060);
    expect(&s, 1, UP);
    press(&s, 0);
    expect(&s, 1, 0);
    quiet(&s);
}

static void test_chord_timing(void) {
    for (unsigned v = UP; v <= DOWN; ++v) {
        CHORD_STATE s = listener(v);
        unsigned gen = s.generation;
        sample(&s, v, ALL, v, 1100);
        quiet(&s);
        keys_set_mask(&s, v, 1200);
        assert(gen == s.generation);
        sample(&s, P | v, ALL, P, 1250);
        assert(s.decision && !strcmp(s.decision, "fire-volume-first"));
        assert(!s.pending_volume && s.hidden_volume == v);
        expect(&s, CHORD_REPORT, v);
        quiet(&s);
        sample(&s, v, ALL, P, 1300);
        sample(&s, 0, ALL, v, 1350);
        quiet(&s);

        /* A new mask, an old hold, or a failed level must not qualify. */
        for (unsigned mode = 0; mode < 3; ++mode) {
            s = listener(v);
            sample(&s, v, ALL, v, 1100);
            quiet(&s);
            if (!mode) keys_set_mask(&s, BOTH, 1110);
            sample(&s, v, ALL, 0, 1120);
            sample(&s, P | v, mode == 1 ? ALL ^ v : ALL, P, mode == 2 ? 1251 : 1130);
            expect(&s, 1, v);
            expect(&s, 2, SHENG_SYSTEM_POWER);
            quiet(&s);
        }
        /* The worker may see either, both or neither level still down. */
        for (unsigned live = 0; live <= ALL; ++live) {
            if (live & ~(P | v)) continue;
            s = listener(BOTH);
            sample(&s, live, ALL, P | v, 1100);
            assert(s.decision && !strcmp(s.decision, "fire"));
            expect(&s, CHORD_REPORT, v);
            sample(&s, 0, ALL, live, 1110);
            sample(&s, 0, ALL, P | (v & ~live), 1111); /* Release ISR raced preceding sample. */
            quiet(&s);
            sample(&s, 0, ALL, P, 1250);
            expect(&s, 2, SHENG_SYSTEM_POWER);
            expect(&s, 2, 0);
            quiet(&s);
        }
        s = listener(BOTH);
        sample(&s, P, ALL, P, 1100);
        sample(&s, 0, ALL, P | v, 1200);
        expect(&s, CHORD_REPORT, v);
        quiet(&s);
        sample(&s, P, ALL, P, 1300);
        sample(&s, v, ALL, P, 1400); /* Live Volume before its ISR. */
        expect(&s, CHORD_REPORT, v);
        sample(&s, 0, ALL, v, 1500);
        quiet(&s);
    }
}

static void test_volume_first(void) {
    for (unsigned v = UP; v <= DOWN; ++v) {
        for (unsigned release = 0; release < 3; ++release) {
            CHORD_STATE s = listener(BOTH);
            sample(&s, v, ALL, v, 1100);
            sample(&s, v, ALL, 0, 1110);
            quiet(&s);
            sample(&s, P | v, ALL, P, 1120);
            expect(&s, CHORD_REPORT, v);
            sample(&s, release == 0 ? P : release == 1 ? v : 0, ALL, 0, 1140);
            sample(&s, 0, ALL, 0, 1150);
            /* A release interrupt can arrive after the worker saw both up. */
            sample(&s, 0, ALL, P | v, 1151);
            assert(!s.pending_volume && !s.hidden_volume && !s.deferred);
            quiet(&s);
        }

        CHORD_STATE s = listener(v);
        sample(&s, v, ALL, v, 1100);
        sample(&s, v, ALL, P, 1120); /* Coalesced Power while Volume held. */
        expect(&s, CHORD_REPORT, v);
        sample(&s, 0, ALL, v, 1130);
        quiet(&s);

        s = listener(v);
        for (unsigned i = 0; i < 3; ++i) {
            sample(&s, v, ALL, v, 1100 + i * 20);
            quiet(&s);
            sample(&s, 0, ALL, v, 1110 + i * 20);
            expect(&s, 1, v);
            expect(&s, 1, 0);
            quiet(&s);
        }
        sample(&s, P, ALL, P, 1170); /* No overlap with the released tap. */
        sample(&s, 0, ALL, P, 1180);
        expect(&s, 2, SHENG_SYSTEM_POWER);
        expect(&s, 2, 0);
        sample(&s, 0, ALL, v, 1190); /* Entire native tap in one batch. */
        expect(&s, 1, v);
        expect(&s, 1, 0);
        quiet(&s);

        s = listener(v);
        press(&s, v);
        quiet(&s);
        press(&s, BOTH);
        assert(!s.pending_volume);
        expect(&s, 1, BOTH);
        press(&s, v);
        expect(&s, 1, v);
        press(&s, 0);
        expect(&s, 1, 0);
        quiet(&s);

        for (unsigned mode = 0; mode < 5; ++mode) {
            s = listener(mode == 0 ? 0 : mode == 1 ? BOTH ^ v : BOTH);
            if (mode == 2) keys_suspend(&s, KEYS_DISPLAY_OFF, 1);
            if (mode == 3) s.display_registered = 0;
            unsigned bits = mode == 4 ? BOTH : v;
            press(&s, bits);
            assert(!s.pending_volume);
            expect(&s, 1, bits);
            press(&s, 0);
            expect(&s, 1, 0);
            quiet(&s);
        }
    }
}

int main(void) {
    test_volume_first();
    test_chord_timing();
    test_native();
    test_single_fire();
    test_dual();
    test_wake_priority();
    test_queue();
    test_cancel();
    test_lease();
    test_failed_reads();
    puts("PASS: test_sheng_key_chords");
    return 0;
}
