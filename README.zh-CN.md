# QcomPower

[English](README.md) | 中文

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

小米平板 6S Pro（`sheng`）高通 PM8550 / PM8550B 电池类微型端口驱动（`QcomPower.sys`）与 GPIO 实体按键驱动（`ShengKeys.sys`）。

## 主要功能

- 经 ADSP `battmgr` 上报电量、双电芯 mWh 容量、健康度与充放电状态
- 音量加/减与电源 GPIO 按键上报
- HyperOS 风格的霍尔盖合/平板模式仲裁，盖合带 400 ms 去抖
- 指纹触摸唤醒通过 [FpcFingerprint](https://github.com/SharkyWoA/FpcFingerprint)（`WinShengFpc` v1.0.50.0+）的 `\Callback\ShengFpcWake` 通知，发出与霍尔开盖相同的 System Wake Up 脉冲。盖合待定、已生效或非平板模式下检测到实际合盖时，均阻止唤醒。两次唤醒至少间隔 2 秒。两驱动共用 `src/WinShengFpcWakeIpc.h`。
- 电源键与音量键组合使用 HID 厂商页 `0xFF58`、用法 1、报告 3。功能报告的字节 1 可启用音量加（1）、音量减（2）、两者（3），或全部关闭（0，默认）。每 3 秒续租一次，12 秒后过期。每次按住电源键最多触发一次，输入报告的字节 1 为 1 或 2。同时按下两个音量键时保留原生行为。

作为子模块集成于 [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng)。

## 许可证

本项目采用 **GNU Affero General Public License v3.0 或更高版本（`AGPL-3.0-or-later`）** 开源，详见 [LICENSE](LICENSE)。
