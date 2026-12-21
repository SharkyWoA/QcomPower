/* Exercise the watchdog's absolute deadlines and the same dequeue as HID. */
#include <assert.h>
#include <stdio.h>
#include "../src/ShengKeyChords.h"

enum { V = MASK_VOL_DOWN, P = MASK_POWER, ALL = MASK_VOLUME | P };

static void sample(CHORD_STATE *s, unsigned bits, uint64_t now, uint64_t power_irq) {
    SHENGKEYS_HALL h = {0};
    keys_process_sample_at(s, &h, (KEY_SAMPLE){bits, ALL}, power_irq ? P : 0,
                           0, 0, s->generation, now, power_irq);
}

static void quiet(CHORD_STATE *s) {
    assert(s->queue.tail == s->queue.head);
}

static void expect(CHORD_STATE *s, unsigned id, unsigned bits) {
    assert(s->queue.tail != s->queue.head);
    KEY_REPORT r = keys_take_report(&s->queue);
    assert(r.id == id && r.bits == bits);
}

static CHORD_STATE pending(uint64_t start) {
    CHORD_STATE s = {0};
    keys_start_session(&s, (KEY_SAMPLE){0, ALL});
    s.display_registered = 1;
    keys_set_mask(&s, V, 1000);
    sample(&s, V, start, 0);
    assert(s.pending_volume == V && s.volume_due_ms == start + CHORD_GRACE_MS);
    quiet(&s);
    return s;
}

static void test_watchdog(void) {
    CHORD_STATE s = pending(1100);
    uint64_t due = s.volume_due_ms;
    for (uint64_t t = 1100; t < due; ++t) {
        assert(keys_volume_tick(&s, t, 0) == due);
        quiet(&s);
    }
    assert(!keys_volume_tick(&s, due, 0));
    expect(&s, 1, V);
    assert(!keys_volume_tick(&s, due + 1, 0));
    sample(&s, V, due + 50, 0);
    quiet(&s);
    sample(&s, 0, due + 80, 0);
    expect(&s, 1, 0);
    quiet(&s);

    /* The worker claimed the IRQ but is still waiting on SPMI. Only the
     * interrupt timestamp decides which side of the deadline won. */
    for (unsigned late = 0; late <= 1; ++late) {
        s = pending(1100);
        assert(keys_volume_tick(&s, due + 2, 1) > due + 2);
        quiet(&s);
        sample(&s, V | P, due + 10, late ? due + 1 : due - 1);
        assert(!keys_volume_tick(&s, due + 11, 0));
        sample(&s, 0, due + 20, 0);
        if (late) {
            expect(&s, 1, V);
            expect(&s, 2, SHENG_SYSTEM_POWER);
            expect(&s, 2, 0);
            expect(&s, 1, 0);
        } else {
            expect(&s, CHORD_REPORT, V);
        }
        quiet(&s);
    }

    /* An early release cancels the old deadline, including on rapid re-press. */
    s = pending(1100);
    sample(&s, 0, 1120, 0);
    expect(&s, 1, V);
    expect(&s, 1, 0);
    sample(&s, V, 1140, 0);
    assert(keys_volume_tick(&s, due, 0) == due + 40);
    sample(&s, MASK_VOLUME, due + 1, 0);
    expect(&s, 1, MASK_VOLUME);
    assert(!keys_volume_tick(&s, due + 40, 0));
    sample(&s, 0, due + 50, 0);
    expect(&s, 1, 0);
    quiet(&s);
}

static void test_lease(void) {
    uint64_t expiry = 1000 + CHORD_TIMEOUT_MS;
    for (unsigned mode = 0; mode < 4; ++mode) {
        CHORD_STATE s = pending(expiry - 30);
        assert(keys_volume_tick(&s, expiry - 1, 0) == expiry);
        quiet(&s);
        if (mode == 0) assert(!keys_volume_tick(&s, expiry, 0));
        if (mode == 1) keys_set_mask(&s, 0, expiry - 1);
        if (mode == 2) keys_set_mask(&s, MASK_VOLUME, expiry - 1);
        if (mode == 3) keys_set_mask(&s, V, expiry);
        expect(&s, 1, V);
        assert(!keys_volume_tick(&s, expiry + 200, 0));
        sample(&s, 0, expiry + 201, 0);
        expect(&s, 1, 0);
        quiet(&s);
    }
    CHORD_STATE s = pending(expiry - 30);
    keys_set_mask(&s, V, expiry - 1);
    assert(keys_volume_tick(&s, expiry, 0) == s.volume_due_ms);
    quiet(&s);
}

static void test_invalidation(void) {
    CHORD_STATE failed = pending(1100);
    SHENGKEYS_HALL h = {0};
    keys_process_sample(&failed, &h, (KEY_SAMPLE){0, MASK_VOL_UP}, V, 0, 0,
                        failed.generation, 1150);
    assert(!keys_volume_tick(&failed, 1300, 0));
    sample(&failed, 0, 1400, 0);
    quiet(&failed);

    for (unsigned reason = KEYS_DISPLAY_OFF; reason <= KEYS_SYSTEM_SLEEP; reason <<= 1) {
        for (unsigned mode = 0; mode < 3; ++mode) {
            CHORD_STATE s = pending(1100);
            if (mode) assert(!keys_volume_tick(&s, s.volume_due_ms, 0));
            if (mode == 2) expect(&s, 1, V);
            keys_suspend(&s, reason, 1);
            assert(!keys_volume_tick(&s, 1400, 0));
            if (mode == 2) expect(&s, 1, 0);
            quiet(&s);
            keys_suspend(&s, reason, 0);
            sample(&s, V, 1500, 0);
            sample(&s, 0, 1550, 0);
            assert(!s.hidden_volume && !s.queue.delivered_volume);
            quiet(&s);
        }
    }
    for (unsigned mode = 0; mode < 3; ++mode) {
        CHORD_STATE s = pending(1100);
        if (mode == 0) keys_invalidate(&s);
        if (mode == 1) keys_sleep(&s); /* Hall sleep */
        if (mode == 2) {
            keys_stop_session(&s);
            assert(!keys_volume_tick(&s, 1300, 0));
            quiet(&s);
            keys_start_session(&s, (KEY_SAMPLE){V, ALL});
        }
        assert(!keys_volume_tick(&s, 1400, 0));
        sample(&s, 0, 1500, 0);
        quiet(&s);
    }
}

int main(void) {
    test_watchdog();
    test_lease();
    test_invalidation();
    puts("PASS: test_shengkeys_timer_host");
}
