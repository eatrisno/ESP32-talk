#pragma once
// Estimated on-air time of one ESP-NOW frame. These are model numbers (preamble + payload at
// the PHY bit rate), not measurements: the exact 802.11 overhead depends on the driver.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"

namespace wt {

constexpr uint32_t kPhyPreambleUs = 192;     // 802.11b long preamble + PLCP header (LR modes assumed equal)
constexpr size_t   kEspNowAirOverhead = 43;  // 24 MAC hdr + 8 action/OUI + 7 vendor element + 4 FCS

// `plain_len` is the payload before our 16 B header and 4 B tag; `phy_kbps` is 250 / 500 / 1000.
constexpr uint32_t airtime_us(size_t plain_len, uint32_t phy_kbps) {
    return kPhyPreambleUs +
           static_cast<uint32_t>((kHeaderLen + plain_len + kTagLen + kEspNowAirOverhead) * 8 * 1000 / phy_kbps);
}

// Share of the 40 ms frame cadence spent transmitting. `extra_per_frame` is the average number
// of additional same-size frames per audio frame (FEC parity = 0.5, a relay hop = 1.0).
constexpr float airtime_duty(size_t plain_len, uint32_t phy_kbps, float extra_per_frame = 0.f) {
    return static_cast<float>(airtime_us(plain_len, phy_kbps)) * (1.f + extra_per_frame) /
           (static_cast<float>(kFrameMs) * 1000.f);
}

}  // namespace wt
