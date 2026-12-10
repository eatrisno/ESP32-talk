#pragma once
// Crash-loop guard: counts crashes in a row (kept in NVS by board_io). After kSafeModeAfter of
// them the node starts in safe mode: radio and voice only, nothing that is not needed to talk.
// A power cycle, a reset by hand or kStableMs without a crash ends the run.
#include <cstdint>

namespace wt {

constexpr uint8_t kSafeModeAfter = 3;
constexpr uint32_t kStableMs = 120000;

// The run of crashes after this boot. `crashed`: this boot followed a panic/watchdog/brownout.
inline uint8_t crash_run_next(uint8_t prev, bool crashed) {
    if (!crashed) return 0;
    return prev < 255 ? static_cast<uint8_t>(prev + 1) : prev;
}

inline bool safe_mode_for(uint8_t crash_run) { return crash_run >= kSafeModeAfter; }

}  // namespace wt
