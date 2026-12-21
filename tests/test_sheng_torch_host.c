/* Simulated PM8550 flash peripheral. No Windows or hardware dependencies. */
#include <assert.h>
#include <stdint.h>
#include <string.h>

static int torch_read(void *ctx, uint8_t reg, uint8_t *val);
static int torch_write(void *ctx, uint8_t reg, uint8_t val);
#include "../src/ShengTorch.h"

typedef struct {
    uint8_t r[256];
    unsigned ops, writes, fail_at, drop, late;
    uint8_t fault_on_module, enabled;
} BUS;

/* Nonzero fields catch unmasked writes and incomplete restoration. */
static const BUS idle = { .r = {
    [0x00] = 1, [0x04] = 0x18, [0x05] = 7, [0x3e] = 0x17,
    [0x42] = 0x8b, [0x46] = 0x12, [0x49] = 0xa6, [0x4a] = 0x80,
    [0x4e] = 0x90, [0xed] = 0x4f
} };

static int torch_read(void *ctx, uint8_t reg, uint8_t *val) {
    BUS *b = ctx;
    if (++b->ops == b->fail_at) return 0;
    *val = b->r[reg];
    return 1;
}

static int torch_write(void *ctx, uint8_t reg, uint8_t val) {
    static const uint8_t writable[256] = {
        [0x3e] = 0xff, [0x42] = 0x7f, [0x46] = 0x80,
        [0x49] = 1, [0x4a] = 0x7f, [0x4e] = 1
    };
    BUS *b = ctx;
    assert(writable[reg] && !((b->r[reg] ^ val) & ~writable[reg]));
    ++b->writes;
    int failed = ++b->ops == b->fail_at;
    if (failed && !b->late) return 0;
    if (b->drop == reg) return 1;  /* ACK, but register did not latch. */
    if (reg == 0x4e && (val & 1)) {
        b->enabled = 1;
        assert((b->r[0x46] & 0x80) && (b->r[0x49] & 1));
        assert((b->r[0x4a] & 0x7f) == 1 && !b->r[0x3e]);
        assert((b->r[0x42] & 0x7f) < 80);
    }
    b->r[reg] = val;
    if (reg == 0x46 && (val & 0x80)) b->r[7] |= b->fault_on_module;
    return !failed;  /* A timed-out write may already have reached the PMIC. */
}

static void clean(TORCH_HW *hw, BUS *b) {
    assert(torch_stop(hw, b) && !hw->dirty);
    assert(!memcmp(b->r, idle.r, sizeof b->r));
}

static void levels(void) {
    for (uint8_t level = 1; level <= 16; ++level) {
        BUS b = idle;
        TORCH_HW hw = {0};
        assert(torch_start(&hw, &b, level, 1000) == TORCH_ON);
        assert(hw.dirty && (b.r[0x4e] & 1));
        assert((b.r[0x42] & 127) + 1 == level * 5);
        assert(torch_update(&hw, &b, level, 5999) == TORCH_ON);
        assert((b.r[0x42] & 127) + 1 == level * 5);
        assert(torch_update(&hw, &b, level, 6000) == TORCH_ON);
        assert((b.r[0x42] & 127) + 1 == (level * 50 + 8) / 16);
        assert(torch_update(&hw, &b, 16, 6001) == TORCH_ON);
        assert((b.r[0x42] & 127) == 49);
        clean(&hw, &b);
    }
}

static void guards(void) {
    static const uint8_t cases[][3] = {
        {4, 0x17, TORCH_UNSUPPORTED}, {5, 4, TORCH_UNSUPPORTED},
        {0x46, 0x80, TORCH_BUSY}, {0x4e, 1, TORCH_BUSY}, {0x4e, 8, TORCH_BUSY},
        {6, 1, TORCH_FAULT}, {7, 1, TORCH_FAULT}, {7, 0x20, TORCH_FAULT},
        {7, 0x40, TORCH_FAULT}, {9, 1, TORCH_FAULT}, {0x10, 1, TORCH_FAULT}
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        BUS b = idle;
        TORCH_HW hw = {0};
        b.r[cases[i][0]] = cases[i][1];
        assert(torch_start(&hw, &b, 1, 1000) == cases[i][2]);
        assert(!hw.dirty && !b.writes);
    }
    BUS b = idle;
    TORCH_HW hw = {0};
    assert(torch_start(&hw, &b, 0, 1000) == TORCH_FAULT);
    assert(torch_start(&hw, &b, 17, 1000) == TORCH_FAULT);
    assert(!hw.dirty && !b.writes);
}

/* Fail each transaction once, including during shutdown. */
static void bus_failures(unsigned late) {
    unsigned count = 0;
    for (unsigned fail = 0; fail <= count; ++fail) {
        TORCH_HW hw = {0};
        BUS b = idle;
        b.fail_at = fail;
        b.late = late;
        int state = torch_start(&hw, &b, 16, 1000);
        if (state == TORCH_ON) state = torch_update(&hw, &b, 8, 6000);
        if (state == TORCH_ON) {
            if (!torch_stop(&hw, &b)) assert(fail && hw.dirty);
        } else assert(fail && state == TORCH_FAULT);
        if (!fail) count = b.ops;
        assert(count && b.ops >= fail);
        clean(&hw, &b);
    }
}

static void lost_writes(void) {
    const uint8_t dropped[] = {0x3e, 0x42, 0x46, 0x49, 0x4a, 0x4e};
    for (unsigned i = 0; i < sizeof dropped; ++i) {
        TORCH_HW hw = {0};
        BUS b = idle;
        b.drop = dropped[i];
        assert(torch_start(&hw, &b, 16, 1000) != TORCH_ON);
        b.drop = 0;
        clean(&hw, &b);
    }
}

static void running_fault(void) {
    TORCH_HW hw = {0};
    BUS b = idle;
    assert(torch_start(&hw, &b, 16, 1000) == TORCH_ON);
    b.r[7] = 0x10; /* OTST2 */
    assert(torch_update(&hw, &b, 16, 1100) == TORCH_FAULT);
    b.drop = 0x4e;
    assert(!torch_stop(&hw, &b) && hw.dirty);
    assert(!(b.r[0x46] & 0x80)); /* Stuck channel, module disabled. */
    b.drop = b.r[7] = 0;
    clean(&hw, &b);

    /* Reopening must not reset the initial peak window. */
    assert(torch_start(&hw, &b, 16, 5999) == TORCH_ON);
    assert(torch_update(&hw, &b, 16, 6000) == TORCH_ON);
    assert((b.r[0x42] & 127) == 49);
    /* A different output became active. Stop ours but leave its supply up. */
    b.r[0x4e] |= 2;
    assert(torch_update(&hw, &b, 1, 6001) != TORCH_ON);
    assert(torch_stop(&hw, &b) && !hw.dirty);
    assert((b.r[0x4e] & 15) == 2 && (b.r[0x46] & 0x80));
}

static void configuration_faults(void) {
    TORCH_HW hw = {0};
    BUS b = idle;
    b.fault_on_module = 0x20; /* OTST1 during setup, before channel enable. */
    assert(torch_start(&hw, &b, 16, 1000) == TORCH_FAULT);
    assert(!b.enabled);
    b.r[7] = b.fault_on_module = 0;
    clean(&hw, &b);

    assert(torch_start(&hw, &b, 16, 7000) == TORCH_ON);
    b.r[0x42] ^= 4;
    unsigned writes = b.writes;
    assert(torch_update(&hw, &b, 1, 7100) == TORCH_FAULT && b.writes == writes);
    b.r[0x4e] |= 8;
    b.drop = 0x4e;
    assert(!torch_stop(&hw, &b) && (b.r[0x46] & 0x80)); /* Shared supply. */
    b.drop = 0;
    b.r[0x4e] &= (uint8_t)~8U;
    clean(&hw, &b);
}

static void lease(void) {
    TORCH_CONTROL c = {.requested = 16};
    assert(!torch_request(&c, 4, 2, 10));
    assert(!torch_request(&c, 5, 17, 10) && !torch_request(&c, 5, 0, 10));
    assert(torch_request(&c, 5, 7, 11) && !torch_active(&c) && c.requested == 7);
    assert(torch_request(&c, 4, 1, 100) && c.state == TORCH_STARTING);
    assert(!torch_request(&c, 4, 1, 200) && !torch_request(&c, 4, 2, 200));
    c.state = TORCH_ON;
    assert(torch_request(&c, 4, 2, 6099));
    assert(torch_request(&c, 5, 16, 12098) && c.expires == 12099);
    assert(!torch_request(&c, 4, 2, 12099) && torch_expired(&c, 12099));
    assert(torch_request(&c, 4, 0, 12100) && c.state == TORCH_STOPPING);
    assert(!torch_request(&c, 4, 1, 12101));
    c.state = TORCH_OFF;
    assert(torch_request(&c, 4, 1, 15000));
    c.state = TORCH_ON;
    for (uint64_t t = 17000; t < 315000; t += 2000)
        assert(torch_request(&c, 4, 2, t));
    assert(!torch_request(&c, 4, 2, 315000) && torch_expired(&c, 315000));
    torch_block(&c, 1, 1);
    torch_block(&c, 2, 1);
    torch_block(&c, 1, 0);
    assert(torch_status(&c) == TORCH_SUSPENDED && c.state == TORCH_STOPPING);
    c.state = TORCH_OFF;
    assert(!torch_request(&c, 4, 1, 316000));
    torch_block(&c, 2, 0);
    assert(torch_status(&c) == TORCH_OFF && !torch_request(&c, 4, 2, 317000));
    assert(torch_request(&c, 4, 1, 318000));
    torch_block(&c, 1, 1);
    torch_block(&c, 1, 0);
    assert(c.state == TORCH_STOPPING && !torch_active(&c));
}

int main(void) {
    lease();
    levels();
    guards();
    bus_failures(0);
    bus_failures(1);
    lost_writes();
    running_fault();
    configuration_faults();
    return 0;
}
