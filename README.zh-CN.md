# QcomPower

[English](README.md) | 中文

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

小米平板 6S Pro（`sheng`）高通 PM8550 / PM8550B 电池类微型端口驱动（`QcomPower.sys`）与 GPIO 实体按键驱动（`ShengKeys.sys`）。

## 主要功能

- 经 ADSP `battmgr` 上报电量、双电芯 mWh 容量、健康度与充放电状态
- 音量加/减与电源 GPIO 按键上报
- 托盘手电筒使用 ShengKeys 独立的 HID 集合（FF58，Usage 4）。报告 4 负责开关、续期与状态查询，报告 5 调节 16 档亮度。只有明确的开启请求才能启用 PM8550 通道 0。
- 按[小米 sheng 原厂配置](https://github.com/MiCode/vendor_qcom_proprietary_camera-devicetree/blob/97759c8131e18ed2d56bca3d15cca5ef011c8abe/sheng-sm8550-camera-sensor.dtsi#L171-L187)，前 5 秒最高 400 mA，之后最高 250 mA。保留硬件保护。熄屏、休眠、控制中心超过 6 秒未续期或单次使用满 5 分钟会请求关灯。整机卡死时软件计时无法保证关灯。
- HyperOS 风格的霍尔盖合/平板模式仲裁，盖合带 400 ms 去抖
- 指纹触摸唤醒通过 [FpcFingerprint](https://github.com/SharkyWoA/FpcFingerprint)（`WinShengFpc` v1.0.50.0+）的 `\Callback\ShengFpcWake` 通知，发出与霍尔开盖相同的 System Wake Up 脉冲。盖合待定、已生效或非平板模式下检测到实际合盖时，均阻止唤醒。两次唤醒至少间隔 2 秒。两驱动共用 `src/WinShengFpcWakeIpc.h`。
- 电源键与音量键组合使用 HID 厂商页 `0xFF58`、用法 1、报告 3。功能报告的字节 1 可启用音量加（1）、音量减（2）、两者（3），或全部关闭（0，默认）。每 3 秒续租一次，12 秒后过期。每次按住电源键最多触发一次，输入报告的字节 1 为 1 或 2。同时按下两个音量键时保留原生行为。

## ShengKeys 2.3.1.3

亮屏且映射租约有效时，按电源键和一个已映射的音量键即可触发。先按电源键或同时按下时立即触发。先按音量键时，请保持按住并在 150 毫秒内按下电源键。识别成功时只发送报告 3，不会改变音量或锁屏。

单独短按音量键时，松开即上报按下和松开。长按满 150 毫秒后开始原生音量调节。双音量键、未映射的按键、熄屏或无租约时的按键均立即上报。映射变更或租约到期时立即上报暂缓的音量按下事件。熄屏、休眠或 PnP 停止时丢弃暂缓的按键及其松开事件。休眠时还会清除未读取的音量报告，并为已经送达的按下事件补发松开报告。租约有效时，单按电源键在松开时上报。唤醒和霍尔盖合仲裁优先。

在 PowerShell 运行 `Get-Content "$env:PUBLIC\winsheng_keys.log" -Tail 10 -Wait` 即可查看实时日志。`KeysStart` 记录设备启动。`Chord fire` 或 `Chord fire-volume-first` 表示报告 3 已入队。`defer` 后出现 `native-release` 表示未检测到符合条件的音量键。其他 `native-*` 和 `cancel-*` 条目说明原因。按键位为音量加 1、音量减 2、电源 4。暂停位为熄屏 1、设备休眠 2、系统休眠 4。若日志停止更新，请检查是否有程序阻止写入，或者文件是否已达到 ShengKeys 的 256 KiB 上限。文件写满后，请归档旧日志并重新运行查看命令。

作为子模块集成于 [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng)。

## 许可证

本项目采用 **GNU Affero General Public License v3.0 或更高版本（`AGPL-3.0-or-later`）** 开源，详见 [LICENSE](LICENSE)。
