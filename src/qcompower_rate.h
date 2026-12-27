/*
 * qcompower_rate.h - Pure C power-state & charge/discharge rate calculation
 * for QcomPower.sys (Windows battc.sys miniclass ABI).
 *
 * Portable across Windows ARM64 kernel builds and host ASan/UBSan unit tests.
 */
#ifndef QCOMPOWER_RATE_H
#define QCOMPOWER_RATE_H

#include <stdint.h>
#include "winsheng_battmgr_ipc.h"

#define QCOMPWR_BATTERY_UNKNOWN_RATE    ((int32_t)0x80000000U)
#define QCOMPWR_BATTERY_POWER_ON_LINE   0x00000001U
#define QCOMPWR_BATTERY_DISCHARGING     0x00000002U
#define QCOMPWR_BATTERY_CHARGING        0x00000004U
#define QCOMPWR_BATTERY_CRITICAL        0x00000008U

static inline void qcompower_compute_ps_and_rate(
    const WINSHENG_BATTMGR_SNAPSHOT *snap,
    uint32_t prev_ps,
    uint32_t pct,
    uint32_t volt_mv,
    uint32_t *out_ps,
    int32_t *out_rate_mw)
{
    int usb_online = -1;
    if (snap->ValidMask & (WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS)) {
        usb_online = (snap->ValidMask & WINSHENG_BM_VALID_USB) ? (snap->UsbOnline != 0U)
                   : (snap->BattStatus == WINSHENG_PSY_STATUS_CHARGING ||
                      snap->BattStatus == WINSHENG_PSY_STATUS_FULL);
    }

    int32_t rate_mw = QCOMPWR_BATTERY_UNKNOWN_RATE;
    if (snap->ValidMask & WINSHENG_BM_VALID_CURR) {
        if (usb_online == 0 && snap->CurrentMa > 0) {
            /* Adapter is gone but the cached battery snapshot still carries the
             * last charging current.  Do not report a stale positive RateMw. */
            rate_mw = QCOMPWR_BATTERY_UNKNOWN_RATE;
        } else {
            int64_t mw = ((int64_t)volt_mv * (int64_t)snap->CurrentMa) / 1000LL;
            if (mw > 200000LL) mw = 200000LL;
            if (mw < -200000LL) mw = -200000LL;
            rate_mw = (int32_t)mw;
        }
    }

    uint32_t ps = prev_ps;
    if (usb_online >= 0) {
        if (usb_online) {
            /* A plugged-in tablet can still draw from the battery when the
             * adapter cannot keep up with the system load.  This happens with
             * SDP, CDP and PD sources, so do not limit the check to SDP.  The
             * old SDP-only path reported CHARGING for a net discharge and the
             * defensive clamp below then changed the real power to exactly
             * zero.  That is what made the control centre show 0.0 W. */
            int net_discharge = ((snap->ValidMask & WINSHENG_BM_VALID_CURR) &&
                                 snap->CurrentMa < -50);
            ps = QCOMPWR_BATTERY_POWER_ON_LINE;
            if (net_discharge) {
                /* Keep the online bit and expose the real battery drain. */
                ps |= QCOMPWR_BATTERY_DISCHARGING;
            } else if (snap->ChargeInhibited != 0U) {
                /* Opt-in SM8550 smart_chg (0x70) bypass holding at limit: AC online, not charging */
            } else if (snap->BattStatus == WINSHENG_PSY_STATUS_FULL || pct >= 100U) {
                /* Full on AC/USB: BATTERY_POWER_ON_LINE only */
            } else if (snap->BattStatus == WINSHENG_PSY_STATUS_NOT_CHARGING && pct >= 98U) {
                /* Top-off complete: BATTERY_POWER_ON_LINE only */
            } else {
                /* Plugged in and below full: report BATTERY_CHARGING so Windows
                 * shows the charging bolt even under brief high boot/load draw on 5V USB. */
                ps |= QCOMPWR_BATTERY_CHARGING;
            }
        } else {
            ps = QCOMPWR_BATTERY_DISCHARGING;
            if (pct <= 2U || (pct <= 4U && volt_mv >= 2500U && volt_mv < 3400U)) {
                ps |= QCOMPWR_BATTERY_CRITICAL;
            }
        }
    }

    /* Windows Battery Miniclass contract: never report a negative RateMw together with
     * BATTERY_CHARGING (contradictory state confuses Power Manager / Taskbar). Preserve
     * BATTERY_UNKNOWN_RATE (0x80000000) when current telemetry is not present. */
    if ((ps & QCOMPWR_BATTERY_CHARGING) && rate_mw != QCOMPWR_BATTERY_UNKNOWN_RATE && rate_mw < 0) {
        rate_mw = 0;
    }

    /* Final guard: off-line discharging must never expose a positive rate. */
    if ((ps & QCOMPWR_BATTERY_DISCHARGING) && !(ps & QCOMPWR_BATTERY_POWER_ON_LINE) &&
        rate_mw != QCOMPWR_BATTERY_UNKNOWN_RATE && rate_mw > 0) {
        rate_mw = QCOMPWR_BATTERY_UNKNOWN_RATE;
    }

    if (out_ps) *out_ps = ps;
    if (out_rate_mw) *out_rate_mw = rate_mw;
}

#endif /* QCOMPOWER_RATE_H */
