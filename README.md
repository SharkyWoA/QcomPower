# QcomPower

English | [中文](README.zh-CN.md)

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Qualcomm PM8550 / PM8550B battery class miniport (`QcomPower.sys`) and GPIO hardware keys driver (`ShengKeys.sys`) for Xiaomi Pad 6S Pro (`sheng`).

## Features

- Battery percentage, dual-cell mWh capacity, SOH, and charging telemetry via ADSP `battmgr`
- Volume Up / Down and Power GPIO key reporting
- The rear flashlight uses a dedicated ShengKeys HID collection (FF58, usage 4). Report 4 controls power and lease renewal and returns status. Report 5 selects one of 16 brightness levels. Only an explicit start can enable PM8550 channel 0.
- The [sheng torch profile](https://github.com/MiCode/vendor_qcom_proprietary_camera-devicetree/blob/97759c8131e18ed2d56bca3d15cca5ef011c8abe/sheng-sm8550-camera-sensor.dtsi#L171-L187) allows up to 400 mA for 5 seconds, then 250 mA. Hardware protection stays in place. The driver requests off at screen-off, sleep, a missed 6-second lease, or 5 minutes. Software timeouts depend on a running OS.
- HyperOS-style Hall lid/tablet arbitration with a 400 ms close debounce
- Fingerprint wake-on-touch uses `\Callback\ShengFpcWake` from [FpcFingerprint](https://github.com/SharkyWoA/FpcFingerprint) (`WinShengFpc` v1.0.50.0+). A touch emits the same System Wake Up pulse as opening the lid. Pending and committed closes block wake, as does a physically closed lid outside tablet mode. Repeat wakes are limited to one every 2 seconds. Both drivers share `src/WinShengFpcWakeIpc.h`.
- Power + Volume shortcuts use HID vendor page `0xFF58`, usage 1, report 3. Set feature byte 1 to enable Volume Up (1), Down (2), both (3), or neither (0, the default). Renew every 3 seconds. The lease expires after 12 seconds. Input byte 1 reports 1 or 2 at most once per Power press. Pressing both volume keys together leaves them native.

## ShengKeys 2.3.1.3

With a live mapping and the display on, press Power and one mapped volume key in either order. Power-first and simultaneous presses trigger immediately. For Volume-first, press Power while still holding Volume within 150 ms. A recognized shortcut sends only report 3, with no volume step or screen lock.

A quick standalone tap sends Volume down and up on release. Holding Volume past 150 ms starts native repeat. Both volume keys together, unmapped keys, screen-off presses and presses without a lease stay immediate. A mask change or lease expiry sends the pending down immediately. Display-off, sleep and PnP stop discard a pending press and suppress its release. Sleep also drops unread volume reports and balances any down already delivered. Power alone with a lease is reported on release. Wake and lid arbitration take priority.

For a live check, run `Get-Content "$env:PUBLIC\winsheng_keys.log" -Tail 10 -Wait` in PowerShell. `KeysStart` records device startup. `Chord fire` or `Chord fire-volume-first` means the driver queued report 3. `defer` followed by `native-release` means it saw Power without a qualifying Volume edge. Other `native-*` and `cancel-*` entries give the reason. The key bits are Up 1, Down 2 and Power 4. The suspend bits are display 1, device 2 and system 4. If lines stop, check for a reader blocking writes or a full log. ShengKeys stops appending at 256 KiB. Archive the file and start a fresh tail when full.

Built as part of [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

Licensed under the **GNU Affero General Public License v3.0 or later (`AGPL-3.0-or-later`)**. See [LICENSE](LICENSE).
