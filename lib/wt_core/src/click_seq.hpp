#pragma once
// Counting quick clicks on the menu button while the menu is closed. The meaning is only known
// once the clicking has stopped, so a click acts kClickGapMs after the last one:
//
//   1 click = open the menu, 2 = ping, 3 = pair, 5 or more = SOS (4 does nothing).
#include <cstdint>

namespace wt {

constexpr uint32_t kClickGapMs = 450;

enum class ClickAction : uint8_t { None, Menu, Ping, Pair, Sos };

inline ClickAction click_action(uint8_t clicks) {
    switch (clicks) {
        case 0: return ClickAction::None;
        case 1: return ClickAction::Menu;
        case 2: return ClickAction::Ping;
        case 3: return ClickAction::Pair;
        case 4: return ClickAction::None;
        default: return ClickAction::Sos;
    }
}

class ClickSeq {
public:
    void click(uint32_t now_ms) {
        if (count_ < 255) count_++;
        last_ms_ = now_ms;
    }
    // Call often. Returns what the finished run of clicks means, once.
    ClickAction poll(uint32_t now_ms) {
        if (!count_ || static_cast<uint32_t>(now_ms - last_ms_) < kClickGapMs) return ClickAction::None;
        // A click stamped a moment after `now_ms` gives a huge difference: not finished yet.
        if (static_cast<int32_t>(now_ms - last_ms_) < 0) return ClickAction::None;
        ClickAction a = click_action(count_);
        count_ = 0;
        return a;
    }
    void reset() { count_ = 0; }
    bool pending() const { return count_ != 0; }

private:
    uint8_t count_ = 0;
    uint32_t last_ms_ = 0;
};

}  // namespace wt
