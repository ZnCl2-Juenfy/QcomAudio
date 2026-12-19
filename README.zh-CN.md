# QcomAudio

[English](README.md) | 中文

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

高通 SM8550 ADSP AudioReach、WCD9380、6 扬声器 Cirrus Logic CS35L43、立体声麦克风、DisplayPort 音频及 ADSP `battmgr`/QSH 桥接驱动（`QcomAudio.sys`）。

## 2.4.27.0 测试版

内置播放和录音端点新增格式预检，24 位 PCM 同时支持每采样 3 字节紧凑格式与 4 字节左对齐格式。DSP 仍使用 32 位时隙中的 24 位有效数据。重启后需验证 Windows 应用能否使用。

- 内置扬声器和麦克风统一使用 48 kHz 双声道，默认 16 位。已移除 2.4.25 新增的采样率和重采样滤波器。DP 音频保持原样。
- 24 位 PCM 在 AudioReach 中使用 Q23。扬声器采用 3.072 MHz 位时钟、32 位时隙，六颗功放均须成功加载原厂 48 kHz 保护参数才会开启 24 位播放。若硬件拒绝该格式，请切回 16 位。
- 播放保留待处理的唤醒信号，定时器每 1 毫秒检查一次。常见的 20 毫秒环形缓冲区最多排队六个 2 毫秒数据块。日志 `[PUMP]` 可查看队列排空次数。麦克风实际有效精度和听感需实机验证。

## 主要功能

- 6 扬声器 CS35L43 官方分频/调音播放与实时参量均衡器
- WCD9380 SoundWire 立体声双麦录音与 DP0 外接音频输出
- ADSP FastRPC/GLINK 桥接，提供电池/PD/MiPPS、环境光与加速度计数据

作为子模块集成于 [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng)。

## 许可证

本项目采用 **GNU Affero General Public License v3.0 或更高版本（`AGPL-3.0-or-later`）** 开源，详见 [LICENSE](LICENSE)。
