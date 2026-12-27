/*
 * test_qcompower_rate_host.c - Host ASan/UBSan unit tests for QcomPower
 * power-state and net-discharge RateMw handling while an adapter is online.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "qcompower_rate.h"

int main(void) {
    WINSHENG_BATTMGR_SNAPSHOT snap;
    uint32_t ps = 0U;
    int32_t rate = 0;

    /* 1. Plugged in below full with net battery discharge: expose the drain
     *    for every adapter type instead of reporting charging with 0 mW. */
    memset(&snap, 0, sizeof(snap));
    snap.ValidMask  = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR;
    snap.UsbOnline  = 1U;
    snap.BattStatus = WINSHENG_PSY_STATUS_DISCHARGING;
    snap.CurrentMa  = -1500;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 60U, 3890U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_DISCHARGING));
    assert(rate == -5835);

    /* 1b. Replay the measured 3.862 V / -521 mA case from the tablet log.
     *    This was previously exported as 0 mW while USB was online. */
    snap.CurrentMa = -521;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_POWER_ON_LINE, 50U, 3862U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_DISCHARGING));
    assert(rate == -2012);

    /* 2. Plugged in and actively charging with positive current: preserve positive RateMw. */
    snap.BattStatus = WINSHENG_PSY_STATUS_CHARGING;
    snap.CurrentMa  = 3000;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 60U, 4000U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING));
    assert(rate == 12000);

    /* 3. Plugged in without WINSHENG_BM_VALID_CURR: preserve BATTERY_UNKNOWN_RATE (0x80000000). */
    snap.ValidMask = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 60U, 4000U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING));
    assert(rate == QCOMPWR_BATTERY_UNKNOWN_RATE);

    /* 4. Unplugged discharging: keep negative RateMw untouched. */
    snap.ValidMask  = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR;
    snap.UsbOnline  = 0U;
    snap.BattStatus = WINSHENG_PSY_STATUS_DISCHARGING;
    snap.CurrentMa  = -2000;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING, 55U, 3900U, &ps, &rate);
    assert(ps == QCOMPWR_BATTERY_DISCHARGING);
    assert(rate == -7800);

    /* 5. Unplugged critical battery: set BATTERY_CRITICAL and keep negative RateMw. */
    snap.CurrentMa = -1000;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 2U, 3350U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_DISCHARGING | QCOMPWR_BATTERY_CRITICAL));
    assert(rate == -3350);

    /* 6. Full on AC/USB: report BATTERY_POWER_ON_LINE only (no BATTERY_CHARGING). */
    snap.UsbOnline  = 1U;
    snap.BattStatus = WINSHENG_PSY_STATUS_FULL;
    snap.CurrentMa  = 0;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING, 100U, 4380U, &ps, &rate);
    assert(ps == QCOMPWR_BATTERY_POWER_ON_LINE);
    assert(rate == 0);

    /* 7. Weak 500 mA SDP computer port with net discharge (< -50 mA). */
    memset(&snap, 0, sizeof(snap));
    snap.ValidMask   = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR;
    snap.UsbOnline   = 1U;
    snap.RealType    = WINSHENG_USB_TYPE_SDP;
    snap.BattStatus  = WINSHENG_PSY_STATUS_CHARGING;
    snap.CurrentMa   = -250;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 60U, 4000U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_DISCHARGING));
    assert(rate == -1000);

    /* 7b. SDP at exact -50 mA boundary (not < -50 mA): still reports charging, clamps rate to 0. */
    snap.CurrentMa = -50;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 60U, 4000U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING));
    assert(rate == 0);

    /* 7c. Non-SDP (e.g. CDP / PD) under load must follow the same rule. */
    snap.RealType  = WINSHENG_USB_TYPE_PD;
    snap.CurrentMa = -400;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 60U, 4000U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_DISCHARGING));
    assert(rate == -1600);

    /* 8. Opt-in SM8550 smart_chg (0x70) hardware bypass holding at limit:
     *    report BATTERY_POWER_ON_LINE WITHOUT BATTERY_CHARGING even at 80% SoC. */
    memset(&snap, 0, sizeof(snap));
    snap.ValidMask       = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR | WINSHENG_BM_VALID_SMART_CHG;
    snap.UsbOnline       = 1U;
    snap.RealType        = WINSHENG_USB_TYPE_PD_PPS;
    snap.BattStatus      = WINSHENG_PSY_STATUS_CHARGING;
    snap.CurrentMa       = 0;
    snap.SmartChgRaw     = 2U;
    snap.ChargeInhibited = 1U;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING, 80U, 4150U, &ps, &rate);
    assert(ps == QCOMPWR_BATTERY_POWER_ON_LINE);
    assert(rate == 0);

    /* 9. Magnitude saturation clamps (+/-200000 mW). */
    memset(&snap, 0, sizeof(snap));
    snap.ValidMask  = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR;
    snap.UsbOnline  = 1U;
    snap.BattStatus = WINSHENG_PSY_STATUS_CHARGING;
    snap.CurrentMa  = 90000;
    qcompower_compute_ps_and_rate(&snap, 0U, 50U, 4000U, &ps, &rate);
    assert(rate == 200000);
    snap.UsbOnline  = 0U;
    snap.BattStatus = WINSHENG_PSY_STATUS_DISCHARGING;
    snap.CurrentMa  = -90000;
    qcompower_compute_ps_and_rate(&snap, 0U, 50U, 4000U, &ps, &rate);
    assert(rate == -200000);

    /* 10. Unplugged while the cached snapshot still carries the last positive
     *     charging current: must not export a stale positive ChargeRate. */
    memset(&snap, 0, sizeof(snap));
    snap.ValidMask  = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR;
    snap.UsbOnline  = 0U;
    snap.BattStatus = WINSHENG_PSY_STATUS_DISCHARGING;
    snap.CurrentMa  = 6994;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING, 74U, 4300U, &ps, &rate);
    assert(ps == QCOMPWR_BATTERY_DISCHARGING);
    assert(rate == QCOMPWR_BATTERY_UNKNOWN_RATE);

    /* 10b. Same stale positive current with only VALID_USB (no VALID_STATUS). */
    snap.ValidMask = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_CURR;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_POWER_ON_LINE, 74U, 4300U, &ps, &rate);
    assert(ps == QCOMPWR_BATTERY_DISCHARGING);
    assert(rate == QCOMPWR_BATTERY_UNKNOWN_RATE);

    /* 10c. Offline with a plausible negative current keeps the negative rate. */
    snap.ValidMask  = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR;
    snap.CurrentMa  = -910;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING, 74U, 4182U, &ps, &rate);
    assert(ps == QCOMPWR_BATTERY_DISCHARGING);
    assert(rate == -3805);

    /* 10d. Final guard: previous state says off-line discharging but no fresh
     *      USB/status bits are present and the current sample is positive. */
    snap.ValidMask = WINSHENG_BM_VALID_CURR;
    snap.CurrentMa = 3000;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 74U, 4000U, &ps, &rate);
    assert(ps == QCOMPWR_BATTERY_DISCHARGING);
    assert(rate == QCOMPWR_BATTERY_UNKNOWN_RATE);

    printf("PASS: test_qcompower_rate_host (online net-discharge + smart_chg inhibit + offline stale-rate + RateMw)\n");
    return 0;
}
