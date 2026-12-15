#include <assert.h>
#include "../src/ShengKeyChords.h"

static void quiet(KEY_EVENTS e) {
    assert(!e.power_down && !e.power_up && !e.chord && !e.volume_changed);
}

int main(void) {
    uint64_t lease = (1000ULL << 2) | 3U;
    assert(chord_mask(lease, 12999) == 3 && chord_mask(lease, 13000) == 0);
    for (unsigned v = 1; v <= 2; v++) {
        CHORD_STATE s = {0};
        KEY_EVENTS e;
        quiet(keys_transition(&s, 0, 4, 3, SHENG_SYSTEM_POWER));
        e = keys_transition(&s, 4, 4 | v, 3, SHENG_SYSTEM_POWER);
        assert(e.chord == v && !e.power_down && !e.volume_changed);
        quiet(keys_transition(&s, 4 | v, 4 | v, 3, SHENG_SYSTEM_POWER));
        quiet(keys_transition(&s, 4 | v, v, 0, SHENG_SYSTEM_POWER));
        quiet(keys_transition(&s, v, 0, 0, SHENG_SYSTEM_POWER));
        e = keys_transition(&s, 0, 4 | v, v, SHENG_SYSTEM_POWER);
        assert(e.chord == v && !e.power_down && !e.volume_changed);
        quiet(keys_transition(&s, 4 | v, 4, v, SHENG_SYSTEM_POWER));
        quiet(keys_transition(&s, 4, 0, v, SHENG_SYSTEM_POWER));
        e = keys_transition(&s, 0, v, 3, SHENG_SYSTEM_POWER);
        assert(e.volume_changed && e.volume == v && !e.chord);
        e = keys_transition(&s, v, 0, 3, SHENG_SYSTEM_POWER);
        assert(e.volume_changed && !e.volume);
        quiet(keys_transition(&s, 0, 4, 3, SHENG_SYSTEM_POWER));
        e = keys_transition(&s, 4, 0, 0, SHENG_SYSTEM_POWER);
        assert(e.power_down && e.power_up && !e.chord);
        e = keys_transition(&s, 0, 4 | v, 3 ^ v, SHENG_SYSTEM_POWER);
        assert(!e.chord && e.volume_changed && e.volume == v);
        e = keys_transition(&s, 4 | v, 0, 3 ^ v, SHENG_SYSTEM_POWER);
        assert(e.power_down && e.power_up && e.volume_changed && !e.volume);
    }
    /* Display off, committed lid close and pending lid close must all wake
     * immediately, even when a mapping is active and Volume is pressed. */
    for (int mode = 0; mode < 4; ++mode) {
        CHORD_STATE s = {0};
        SHENGKEYS_HALL hall = {0};
        hall.effective_lid_closed = mode == 1;
        hall.deadline_ms = mode == 2 ? 100U : 0U;
        uint8_t power = shengkeys_hall_power(&hall, mode == 0, mode == 3);
        KEY_EVENTS e = keys_transition(&s, 0, MASK_POWER, 3, power);
        assert(e.power_down == SHENG_SYSTEM_WAKE && !e.chord && !s.deferred);
        e = keys_transition(&s, MASK_POWER, MASK_POWER | MASK_VOL_DOWN, 3, SHENG_SYSTEM_POWER);
        assert(!e.chord && e.volume == MASK_VOL_DOWN);
        e = keys_transition(&s, MASK_POWER | MASK_VOL_DOWN, 0, 3, SHENG_SYSTEM_POWER);
        assert(e.power_up && !e.power_down && !e.volume && !e.chord);
    }
    for (unsigned prev = 0; prev < 8; ++prev)
        for (unsigned cur = 0; cur < 8; ++cur) {
            CHORD_STATE s = {0};
            KEY_EVENTS e = keys_transition(&s, prev, cur, 0, SHENG_SYSTEM_POWER);
            assert(!e.chord && e.volume == (cur & 3));
            assert(e.volume_changed == !!((prev ^ cur) & 3));
            assert(e.power_down == !!(cur & ~prev & 4));
            assert(e.power_up == !!(prev & ~cur & 4));
        }
}
