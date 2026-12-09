#pragma once
// Host-testable adaptive PHY rate & bulk payload controller.
// Combines EMA-smoothed RSSI, sliding-window TX PDR / retry ratio, asymmetric hysteresis,
// and a post-demotion cooldown timer (5-10 s) to prevent rate flapping across:
//   PhyRate::LR_250K <-> PhyRate::LR_500K <-> PhyRate::R_1M_L
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"

namespace wt {

enum class PhyRate : uint8_t {
    LR_250K = 0,
    LR_500K = 1,
    R_1M_L  = 2,
};

struct LinkSample {
    uint32_t now_ms = 0;
    int      active_direct_peers = 0;
    bool     has_relayed_peer = false;
    int8_t   worst_rssi_dbm = -100;
    uint32_t tx_ok_delta = 0;
    uint32_t tx_fail_delta = 0;
    uint32_t tx_retry_delta = 0;
    // Time since the newest packet heard directly from any peer. Voice is broadcast (no ACK), so
    // silence is the only loss signal at faster rates: a stale link must fall back to LR 250k.
    uint32_t newest_direct_age_ms = 0;
};

class AdaptiveRateController {
public:
    static constexpr uint32_t kPromoteHoldMs = 3000;   // sustained clean signal before promotion
    static constexpr uint32_t kCooldownMs    = 7000;   // 7 s post-demotion cooldown (within 5-10 s)
    static constexpr uint32_t kStaleMs       = 3000;   // no direct packet this long: back to LR 250k

    void reset(PhyRate initial = PhyRate::LR_250K);
    PhyRate update(PhyRate current, const LinkSample& s);

    float rssi_ema() const { return rssi_ema_; }
    float pdr_ema() const { return pdr_ema_; }
    float retry_rate_ema() const { return retry_ema_; }
    bool in_cooldown(uint32_t now_ms) const {
        return has_demoted_ && static_cast<int32_t>(now_ms - last_demote_ms_) < static_cast<int32_t>(kCooldownMs);
    }
    bool bulk_loss_degraded() const { return pdr_ema_ < 0.92f || retry_ema_ > 0.12f; }

    // Adaptive bulk plaintext target: 1,450 B (1,470 B OTA) on clean 500k/1M links,
    // capped to <=230 B (<=250 B OTA) on LR_250K or when retries/loss rise.
    size_t recommended_bulk_plain(PhyRate rate, bool espnow_v2_available) const;

    // Automatic TX power backoff (quarter-dBm: 32 = 8 dBm, 52 = 13 dBm, max_qdbm = 20 dBm)
    // when all active peers are direct, loss-free, and at close range.
    int8_t recommended_tx_power_qdbm(int8_t max_qdbm, const LinkSample& s) const;

private:
    bool     rssi_init_ = false;
    float    rssi_ema_ = -80.f;
    float    pdr_ema_ = 1.0f;
    float    retry_ema_ = 0.0f;
    bool     has_demoted_ = false;
    uint32_t last_demote_ms_ = 0;
    uint32_t promote_start_ms_ = 0;
    PhyRate  promote_target_ = PhyRate::LR_250K;
};

}  // namespace wt
