/* Xiaomi Pad 6S Pro (sheng), PM8550 FLASH_LED, SID 1, peripheral EE.
 * The caller supplies byte I/O and serializes all hardware work on one
 * PASSIVE_LEVEL thread. Host tests supply a register file instead.
 * Board limits: MiCode vendor_qcom_proprietary_camera-devicetree,
 * sheng-sm8550-camera-sensor.dtsi @ 97759c8131e1, pm8550_torch0.
 */
#pragma once
#include <stdint.h>

#define TORCH_POWER_REPORT 4U
#define TORCH_LEVEL_REPORT 5U
#define TORCH_LEVELS      16U
#define TORCH_LEASE_MS  6000U
#define TORCH_LIMIT_MS 300000U
#define TORCH_PEAK_MS   5000U

enum {
    TORCH_OFF, TORCH_ON, TORCH_STARTING, TORCH_STOPPING, TORCH_UNSUPPORTED,
    TORCH_FAULT, TORCH_BUSY, TORCH_SUSPENDED, TORCH_TIMEOUT
};

typedef struct {
    uint64_t expires, end;
    uint8_t state, requested, applied, blocked;
} TORCH_CONTROL;

/* Under pending_lock. Only an explicit start may open a new session. An
 * adjustment, late keepalive or wake can never resurrect an expired one. */
static inline int torch_active(const TORCH_CONTROL *c) {
    return c->state == TORCH_ON || c->state == TORCH_STARTING;
}

static inline int torch_expired(const TORCH_CONTROL *c, uint64_t now) {
    return now >= c->expires || now >= c->end;
}

static inline void torch_block(TORCH_CONTROL *c, uint8_t reason, int block) {
    if (block) {
        c->blocked |= reason;
        if (torch_active(c)) c->state = TORCH_STOPPING;
    } else c->blocked &= (uint8_t)~reason;
}

static inline uint8_t torch_status(const TORCH_CONTROL *c) {
    return c->blocked && c->state != TORCH_UNSUPPORTED && c->state != TORCH_FAULT
        ? TORCH_SUSPENDED : c->state;
}

static inline int torch_request(TORCH_CONTROL *c, uint8_t id, uint8_t value, uint64_t now) {
    if (id == TORCH_POWER_REPORT && value == 0) {
        if (torch_active(c)) c->state = TORCH_STOPPING;
        return 1;
    }
    if (c->blocked || c->state == TORCH_STOPPING || c->state == TORCH_UNSUPPORTED)
        return 0;
    if (id == TORCH_LEVEL_REPORT) {
        if (!value || value > TORCH_LEVELS) return 0;
        c->requested = value;
        return 1;
    }
    if (id != TORCH_POWER_REPORT) return 0;
    if (value == 1 && !torch_active(c)) {
        c->end = now + TORCH_LIMIT_MS;
        c->state = TORCH_STARTING;
    } else if (value != 2 || c->state != TORCH_ON || torch_expired(c, now)) {
        return 0;
    }
    c->expires = now + TORCH_LEASE_MS;
    return 1;
}

static int torch_read(void *ctx, uint8_t reg, uint8_t *val);
static int torch_write(void *ctx, uint8_t reg, uint8_t val);

enum { T_RES, T_CURRENT, T_TIMER, T_STROBE, T_MODULE, T_ENABLE, T_COUNT };
static const uint8_t torch_reg[T_COUNT]  = { 0x49, 0x42, 0x3e, 0x4a, 0x46, 0x4e };
static const uint8_t torch_mask[T_COUNT] = { 0x01, 0x7f, 0xff, 0x7f, 0x80, 0x01 };

typedef struct {
    uint64_t peak_end, next_peak;
    uint8_t saved[T_COUNT];
    uint8_t dirty, current;
} TORCH_HW;

static inline int torch_match(void *ctx, uint8_t reg, uint8_t mask, uint8_t value) {
    uint8_t v;
    return torch_read(ctx, reg, &v) && (v & mask) == value;
}

static inline int torch_healthy(void *ctx) {
    /* Open/short, supply/current/thermal, channel timeout and live faults. */
    return torch_match(ctx, 0x06, 3, 0) && torch_match(ctx, 0x07, 0x7f, 0) &&
           torch_match(ctx, 0x09, 1, 0) && torch_match(ctx, 0x10, 1, 0);
}

/* A bus timeout may occur after a write reached the PMIC. Mark it dirty
 * before writing. Neither the thermal thresholds nor the clamp are touched. */
static inline int torch_field(TORCH_HW *h, void *ctx, unsigned i, uint8_t value) {
    uint8_t v, mask = torch_mask[i], reg = torch_reg[i];
    if (!torch_read(ctx, reg, &v)) return 0;
    value &= mask;
    /* Never adopt a module/channel switched on by another writer. */
    if (value && ((i == T_ENABLE && (v & 0x0f)) || (i == T_MODULE && (v & 0x80))))
        return 0;
    if ((v & mask) == value) return 1;
    h->dirty |= (uint8_t)(1U << i);
    return torch_write(ctx, reg, (uint8_t)((v & ~mask) | value)) &&
           torch_match(ctx, reg, mask, value);
}

/* Channel first, module only if idle, then restore channel zero's settings.
 * A failed readback keeps the operation pending for the next cleanup pass. */
static inline int torch_stop(TORCH_HW *h, void *ctx) {
    for (int i = T_COUNT - 1; i >= 0; --i) {
        unsigned bit = 1U << i;
        if (!(h->dirty & bit)) continue;
        if (i < T_MODULE && !torch_match(ctx, 0x4e, 1, 0)) return 0;
        if (i == T_MODULE) {
            uint8_t en;
            if (!torch_read(ctx, 0x4e, &en) || (en & 1)) return 0;
            if (en & 0x0e) {
                h->dirty &= (uint8_t)~bit;
                continue;
            }
        }
        if (!torch_field(h, ctx, (unsigned)i, h->saved[i])) {
            /* If channel disable failed, cut our module supply only when
             * no other channel needs it. Keep both dirty bits for retry. */
            if (i == T_ENABLE && (h->dirty & (1U << T_MODULE)) &&
                torch_match(ctx, 0x4e, 0x0e, 0))
                (void)torch_field(h, ctx, T_MODULE, 0);
            return 0;
        }
        h->dirty &= (uint8_t)~bit;
    }
    return 1;
}

/* 5 mA/code, zero based. The slider is relative to the current phase. */
static inline uint8_t torch_code(const TORCH_HW *h, uint8_t level, uint64_t now) {
    unsigned steps = now < h->peak_end ? 80U : 50U;
    return (uint8_t)((level * steps + TORCH_LEVELS / 2) / TORCH_LEVELS - 1);
}

/* Verify the whole channel before enabling it and on every tick. A
 * changed target is a fault, not permission to overwrite another writer. */
static inline int torch_configured(const TORCH_HW *h, void *ctx) {
    return torch_match(ctx, 0x46, 0x80, 0x80) && torch_match(ctx, 0x49, 1, 1) &&
           torch_match(ctx, 0x4a, 0x7f, 1) && torch_match(ctx, 0x3e, 0xff, 0) &&
           torch_match(ctx, 0x42, 0x7f, h->current) && torch_healthy(ctx);
}

static inline uint8_t torch_update(TORCH_HW *h, void *ctx, uint8_t level, uint64_t now) {
    if (!level || level > TORCH_LEVELS || !(h->dirty & (1U << T_ENABLE)) ||
        !torch_match(ctx, 0x4e, 0x0f, 1) || !torch_configured(h, ctx)) return TORCH_FAULT;
    h->next_peak = now + TORCH_PEAK_MS;
    uint8_t target = torch_code(h, level, now);
    if (target != h->current && !torch_field(h, ctx, T_CURRENT, target)) return TORCH_FAULT;
    h->current = target;
    return TORCH_ON;
}

static inline uint8_t torch_start(TORCH_HW *h, void *ctx, uint8_t level, uint64_t now) {
    uint8_t type, subtype;
    if (!level || level > TORCH_LEVELS || h->dirty) return TORCH_FAULT;
    if (!torch_read(ctx, 0x04, &type) || !torch_read(ctx, 0x05, &subtype))
        return TORCH_FAULT;
    if (type != 0x18 || subtype != 0x07) return TORCH_UNSUPPORTED;
    for (unsigned i = 0; i < T_COUNT; ++i) {
        if (!torch_read(ctx, torch_reg[i], &h->saved[i])) return TORCH_FAULT;
    }
    if ((h->saved[T_ENABLE] & 0x0f) || (h->saved[T_MODULE] & 0x80)) return TORCH_BUSY;
    if (!torch_healthy(ctx)) return TORCH_FAULT;
    /* Rapid toggles do not restart the peak window. */
    if (now >= h->next_peak) h->peak_end = now + TORCH_PEAK_MS;
    h->next_peak = now + TORCH_PEAK_MS;
    h->current = torch_code(h, level, now);
    if (!torch_field(h, ctx, T_RES, 1) ||
        !torch_field(h, ctx, T_CURRENT, h->current) ||
        !torch_field(h, ctx, T_TIMER, 0) ||
        !torch_field(h, ctx, T_STROBE, 1) ||
        !torch_match(ctx, 0x4e, 0x0f, 0) || !torch_match(ctx, 0x46, 0x80, 0) ||
        !torch_field(h, ctx, T_MODULE, 0x80) || !torch_configured(h, ctx) ||
        !torch_field(h, ctx, T_ENABLE, 1)) return TORCH_FAULT;
    return torch_update(h, ctx, level, now);
}
