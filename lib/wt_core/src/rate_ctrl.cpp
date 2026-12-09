#include "rate_ctrl.hpp"

namespace wt {

void AdaptiveRateController::reset(PhyRate) {
    rssi_init_ = false;
    rssi_ema_ = -80.f;
    pdr_ema_ = 1.0f;
    retry_ema_ = 0.0f;
    has_demoted_ = false;
    last_demote_ms_ = 0;
    promote_start_ms_ = 0;
    promote_target_ = PhyRate::LR_250K;
}

PhyRate AdaptiveRateController::update(PhyRate current, const LinkSample& s) {
    // Update sliding EMA of PDR and retry ratio when packets were sent in this interval.
    uint32_t total_attempts = s.tx_ok_delta + s.tx_fail_delta;
    if (total_attempts > 0) {
        float inst_pdr = static_cast<float>(s.tx_ok_delta) / static_cast<float>(total_attempts);
        float inst_retry = static_cast<float>(s.tx_retry_delta) / static_cast<float>(total_attempts);
        if (inst_retry > 1.0f) inst_retry = 1.0f;
        pdr_ema_ += (inst_pdr - pdr_ema_) * 0.35f;
        retry_ema_ += (inst_retry - retry_ema_) * 0.35f;
    } else {
        // Gentle recovery toward clean baseline when link is idle so old transient spikes decay.
        pdr_ema_ += (1.0f - pdr_ema_) * 0.05f;
        retry_ema_ += (0.0f - retry_ema_) * 0.05f;
    }

    // Multi-hop, zero direct peers, or a direct link gone quiet (its last RSSI is stale and the
    // peer may only be out of reach at this faster rate): drop to maximum-sensitivity LR 250k.
    if (s.active_direct_peers <= 0 || s.has_relayed_peer || s.newest_direct_age_ms > kStaleMs) {
        promote_start_ms_ = 0;
        if (current != PhyRate::LR_250K) {
            has_demoted_ = true;
            last_demote_ms_ = s.now_ms;
        }
        return PhyRate::LR_250K;
    }

    float rssi = static_cast<float>(s.worst_rssi_dbm);
    if (!rssi_init_) {
        rssi_ema_ = rssi;
        rssi_init_ = true;
    } else {
        // Asymmetric smoothing: track signal drops faster than signal rises.
        float alpha = (rssi < rssi_ema_) ? 0.45f : 0.25f;
        rssi_ema_ += (rssi - rssi_ema_) * alpha;
    }

    // 1. Immediate asymmetric demotions (safety first, no hold delay).
    if (current == PhyRate::R_1M_L) {
        if (rssi_ema_ <= -75.f || pdr_ema_ < 0.75f) {
            promote_start_ms_ = 0;
            has_demoted_ = true;
            last_demote_ms_ = s.now_ms;
            return PhyRate::LR_250K;
        }
        if (rssi_ema_ <= -64.f || pdr_ema_ < 0.90f || retry_ema_ > 0.15f) {
            promote_start_ms_ = 0;
            has_demoted_ = true;
            last_demote_ms_ = s.now_ms;
            return PhyRate::LR_500K;
        }
    } else if (current == PhyRate::LR_500K) {
        if (rssi_ema_ <= -75.f || pdr_ema_ < 0.85f || retry_ema_ > 0.25f) {
            promote_start_ms_ = 0;
            has_demoted_ = true;
            last_demote_ms_ = s.now_ms;
            return PhyRate::LR_250K;
        }
    }

    // 2. Cooldown guard after any demotion to eliminate ping-pong flapping.
    if (in_cooldown(s.now_ms)) {
        promote_start_ms_ = 0;
        return current;
    }

    // 3. Stepwise promotion with sustained hold time.
    PhyRate desired = current;
    if (current == PhyRate::LR_250K) {
        if (rssi_ema_ >= -65.f && pdr_ema_ >= 0.95f && retry_ema_ <= 0.10f) {
            desired = PhyRate::LR_500K;
        }
    } else if (current == PhyRate::LR_500K) {
        if (rssi_ema_ >= -55.f && pdr_ema_ >= 0.98f && retry_ema_ <= 0.05f) {
            desired = PhyRate::R_1M_L;
        }
    }

    if (desired != current) {
        if (promote_start_ms_ == 0 || promote_target_ != desired) {
            promote_start_ms_ = s.now_ms ? s.now_ms : 1;
            promote_target_ = desired;
        } else if (s.now_ms - promote_start_ms_ >= kPromoteHoldMs) {
            promote_start_ms_ = 0;
            return desired;
        }
    } else {
        promote_start_ms_ = 0;
    }

    return current;
}

size_t AdaptiveRateController::recommended_bulk_plain(PhyRate rate, bool espnow_v2_available) const {
    if (!espnow_v2_available) return kMaxPlainV1;
    if (rate == PhyRate::LR_250K || bulk_loss_degraded()) return kMaxPlainV1;
    return kMaxPlainV2;
}

int8_t AdaptiveRateController::recommended_tx_power_qdbm(int8_t max_qdbm, const LinkSample& s) const {
    if (s.active_direct_peers <= 0 || s.has_relayed_peer || !rssi_init_ || bulk_loss_degraded()) {
        return max_qdbm;
    }
    if (rssi_ema_ >= -45.f) return 32;  // 8.0 dBm (6.3 mW): eliminates close-range USB VBUS RF buzz
    if (rssi_ema_ >= -60.f) return 52;  // 13.0 dBm (20 mW): clean indoor range
    return max_qdbm;                    // full 20.0 dBm (100 mW)
}

}  // namespace wt
