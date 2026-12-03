/*
 * test_qcompower_rate_host.c - Host ASan/UBSan unit tests for QcomPower
 * power-state and negative RateMw clamping under BATTERY_CHARGING.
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

    /* 1. Plugged in below full with negative battery current (high load on 5V USB):
     *    must report BATTERY_POWER_ON_LINE | BATTERY_CHARGING and clamp RateMw to 0. */
    memset(&snap, 0, sizeof(snap));
    snap.ValidMask  = WINSHENG_BM_VALID_USB | WINSHENG_BM_VALID_STATUS | WINSHENG_BM_VALID_CURR;
    snap.UsbOnline  = 1U;
    snap.BattStatus = WINSHENG_PSY_STATUS_DISCHARGING;
    snap.CurrentMa  = -1500;
    qcompower_compute_ps_and_rate(&snap, QCOMPWR_BATTERY_DISCHARGING, 60U, 3890U, &ps, &rate);
    assert(ps == (QCOMPWR_BATTERY_POWER_ON_LINE | QCOMPWR_BATTERY_CHARGING));
    assert(rate == 0);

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

    /* 7. Magnitude saturation clamps (+/-200000 mW). */
    snap.BattStatus = WINSHENG_PSY_STATUS_CHARGING;
    snap.CurrentMa  = 90000;
    qcompower_compute_ps_and_rate(&snap, 0U, 50U, 4000U, &ps, &rate);
    assert(rate == 200000);
    snap.UsbOnline  = 0U;
    snap.BattStatus = WINSHENG_PSY_STATUS_DISCHARGING;
    snap.CurrentMa  = -90000;
    qcompower_compute_ps_and_rate(&snap, 0U, 50U, 4000U, &ps, &rate);
    assert(rate == -200000);

    printf("PASS: test_qcompower_rate_host (BATTERY_CHARGING negative RateMw clamp + state transitions)\n");
    return 0;
}
