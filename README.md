# QcomPower

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Qualcomm PM8550 / PM8550B PMIC GLINK battery class miniport and GPIO hardware keys driver (`QcomPower.inf`, `ShengKeys.inf`, v2.1.3.0) for Windows 11 ARM64 on Xiaomi Pad 6S Pro (`sheng`).

## Contents

- **Battery Class Driver** (`src/QcomPower.c`, `src/ShengBattmgr.c`, `src/QcomGlink.c`, `src/QcomSmem.c`, `src/qcompower_rate.h`, `src/winsheng_battmgr_ipc.h`):
  - Consumes ADSP `battmgr` IPC v2 telemetry from [`SharkyWoA/QcomAudio`](https://github.com/SharkyWoA/QcomAudio) (health / SOH, `smart_chg` inhibit, FG1/FG2 mWh reporting, weak SDP net-discharge handling, clamped `BATTERY_CHARGING` rate)
- **Hardware Keys Driver** (`src/ShengKeys.c`, `ShengKeys.inf`): Volume & power button GPIO HID reporting
- **Host Unit Tests**: `tests/test_qcompower_rate_host.c` (ASan+UBSan verified)

Part of [`SharkyWoA/SharkyWoA-sheng`](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

This project is free software: you can redistribute it and/or modify it under the terms of the **GNU Affero General Public License** as published by the Free Software Foundation, either **version 3** of the License, or (at your option) any later version (`AGPL-3.0-or-later`).

This program is distributed in the hope that it will be useful, but **WITHOUT ANY WARRANTY**; without even the implied warranty of **MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE**. See the [LICENSE](LICENSE) file for the full GNU Affero General Public License v3.0 text.
