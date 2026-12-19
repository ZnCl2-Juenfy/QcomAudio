# QcomAudio

English | [中文](README.zh-CN.md)

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Qualcomm SM8550 ADSP AudioReach, WCD9380, 6× Cirrus Logic CS35L43 speaker, stereo microphone, DisplayPort audio, and ADSP `battmgr`/QSH bridge driver (`QcomAudio.sys`).

## 2.4.25.0 test build

- Stereo S16 capture at 16, 32 or 48 kHz programs both TX decimators and AudioReach with 10 ms slots.
- Speakers accept 44.1, 48 and 96 kHz. With the supplied untagged profiles, a fixed-point FIR converts the two additional inputs to 48 kHz before EQ and stock Halo protection. Both require all six protected amplifiers.
- A native clock change requires six separate OEM profiles explicitly tagged for the target rate. This path is unverified. Never relabel the stock coefficients. See `[SPK]` for input and hardware rates. Defaults and DP stay at 48 kHz.

## Features

- 6-speaker CS35L43 playback with official crossover/EQ tuning and real-time parametric EQ
- WCD9380 SoundWire stereo microphone capture and DP0 external audio
- ADSP FastRPC/GLINK bridge for battery/PD/MiPPS, ambient light, and accelerometer telemetry

Built as part of [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

Licensed under the **GNU Affero General Public License v3.0 or later (`AGPL-3.0-or-later`)**. See [LICENSE](LICENSE).
