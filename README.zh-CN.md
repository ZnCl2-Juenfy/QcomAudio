# QcomAudio

[English](README.md) | 中文

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

高通 SM8550 ADSP AudioReach、WCD9380、6 扬声器 Cirrus Logic CS35L43、立体声麦克风、DisplayPort 音频及 ADSP `battmgr`/QSH 桥接驱动（`QcomAudio.sys`）。

## 2.4.25.0 测试版

- 内置麦克风可选 16、32、48 kHz 双声道 16 位 PCM。TX 抽取器、AudioReach 和 10 ms 缓冲随采样率切换。
- 扬声器可接收 44.1、48、96 kHz。现有六份原厂保护文件没有标明新增采样率，驱动会先做定点滤波和采样率转换，再在 48 kHz 下执行均衡、分频和保护。新增输入要求六颗功放的 Halo 都启动成功。
- 仅当六份独立的原厂调音文件明确标注目标频率时，驱动才尝试切换硬件时钟。该路径尚未实机验证。请勿自行修改原厂文件的采样率字段。`[SPK]` 日志区分输入和硬件采样率。默认值和 DP 均保持 48 kHz。

## 主要功能

- 6 扬声器 CS35L43 官方分频/调音播放与实时参量均衡器
- WCD9380 SoundWire 立体声双麦录音与 DP0 外接音频输出
- ADSP FastRPC/GLINK 桥接，提供电池/PD/MiPPS、环境光与加速度计数据

作为子模块集成于 [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng)。

## 许可证

本项目采用 **GNU Affero General Public License v3.0 或更高版本（`AGPL-3.0-or-later`）** 开源，详见 [LICENSE](LICENSE)。
