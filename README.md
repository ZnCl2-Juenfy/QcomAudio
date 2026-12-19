# QcomAudio

English | [中文](README.zh-CN.md)

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Qualcomm SM8550 ADSP AudioReach, WCD9380, 6× Cirrus Logic CS35L43 speaker, stereo microphone, DisplayPort audio, and ADSP `battmgr`/QSH bridge driver (`QcomAudio.sys`).

## 2.4.27.0 test build

Both built-in WaveRT filters now handle format proposals before opening a stream. 24-bit PCM supports both packed 3-byte and left-aligned 4-byte samples. The DSP still uses a 32-bit slot with 24 valid bits. Verify application support with WASAPI after reboot.

- Built-in speakers and microphones use 48 kHz stereo. The default remains 16-bit PCM. The additional sample rates and FIR conversion in 2.4.25 have been removed. DisplayPort is unchanged.
- AudioReach uses Q23 for 24-bit PCM. Speaker playback uses 32-bit I²S slots at 3.072 MHz and requires all six protected amplifiers to start with their stock 48 kHz profiles. If the hardware rejects the format, select 16-bit PCM.
- Playback preserves pending wakeups and polls at 1 ms with up to six 2 ms packets on a typical 20 ms ring. Check `[PUMP]` in the driver log for queue drains. Effective microphone resolution and audible results need device testing.

## Features

- 6-speaker CS35L43 playback with official crossover/EQ tuning and real-time parametric EQ
- WCD9380 SoundWire stereo microphone capture and DP0 external audio
- ADSP FastRPC/GLINK bridge for battery/PD/MiPPS, ambient light, and accelerometer telemetry

Built as part of [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

Licensed under the **GNU Affero General Public License v3.0 or later (`AGPL-3.0-or-later`)**. See [LICENSE](LICENSE).
