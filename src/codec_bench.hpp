#pragma once
// On-chip codec benchmark (`codecbench`): Opus encode/decode time per 40 ms frame, heap and stack
// use, on the mic task's core and priority. Measured (fixed-point libopus, ESP32-S3 240 MHz):
// 12 kbit/s complexity 0 encodes in ~11 ms (max 14) of each 40 ms frame, decodes in ~1.7 ms,
// ~4 KB of task stack. The floating-point build took ~38 ms and 19 KB: keep it fixed-point.
namespace codec_bench {
bool start();
}
