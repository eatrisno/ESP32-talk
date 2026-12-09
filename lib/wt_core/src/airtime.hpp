#pragma once
// Estimated on-air time of one ESP-NOW frame: fixed per-packet overhead + bytes at the PHY bit rate.
// The LR overhead is measured (ESP32-S3, IDF 5.5, LR 250k, broadcast, send -> on_sent time):
// a 44 B frame took 4.42 ms and a 186 B frame 8.77 ms, i.e. ~32 us per byte plus ~3.1 ms per
// packet, of which ~1.7 ms is not explained by the bytes below (LR preamble + driver turnaround).
// So at LR, fewer and larger packets beat many small ones.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"

namespace wt {

constexpr uint32_t kPhyPreambleUs = 192;     // 802.11b long preamble + PLCP header (1 Mbps)
constexpr uint32_t kLrPacketOverheadUs = 1700;  // LR modes (measured at 250k, assumed at 500k)
constexpr size_t   kEspNowAirOverhead = 43;  // 24 MAC hdr + 8 action/OUI + 7 vendor element + 4 FCS

// `plain_len` is the payload before our 16 B header and 4 B tag; `phy_kbps` is 250 / 500 / 1000.
constexpr uint32_t airtime_us(size_t plain_len, uint32_t phy_kbps) {
    return (phy_kbps < 1000 ? kLrPacketOverheadUs : kPhyPreambleUs) +
           static_cast<uint32_t>((kHeaderLen + plain_len + kTagLen + kEspNowAirOverhead) * 8 * 1000 / phy_kbps);
}

// Share of the 40 ms frame cadence spent transmitting. `extra_per_frame` is the average number
// of additional same-size frames per audio frame (FEC parity = 0.5, a relay hop = 1.0).
constexpr float airtime_duty(size_t plain_len, uint32_t phy_kbps, float extra_per_frame = 0.f) {
    return static_cast<float>(airtime_us(plain_len, phy_kbps)) * (1.f + extra_per_frame) /
           (static_cast<float>(kFrameMs) * 1000.f);
}

}  // namespace wt
