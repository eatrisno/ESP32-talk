#include "flight_log.hpp"

#include <cstring>

namespace wt {
namespace {
constexpr uint32_t kMagic = 0x4C465457;  // "WTFL"
struct SectorHeader {
    uint32_t magic;
    uint32_t seq;
    uint8_t pad[kFlightRecLen - 8];
};
static_assert(sizeof(SectorHeader) == kFlightRecLen, "header takes one record slot");
}  // namespace

bool FlightLog::header(size_t sector, uint32_t* seq) {
    SectorHeader h;
    if (!st_->read(sector * kFlightSector, &h, sizeof h)) return false;
    if (h.magic != kMagic || h.seq == 0 || h.seq == 0xFFFFFFFFu) return false;
    *seq = h.seq;
    return true;
}

bool FlightLog::begin(FlightStorage* st, size_t sectors) {
    st_ = nullptr;
    cur_ = -1;
    seq_ = 0;
    slot_ = 0;
    if (!st || sectors < 2) return false;
    st_ = st;
    sectors_ = sectors;
    for (size_t s = 0; s < sectors_; s++) {
        uint32_t seq;
        if (header(s, &seq) && seq > seq_) {
            seq_ = seq;
            cur_ = static_cast<int>(s);
        }
    }
    if (cur_ < 0) return true;
    // First unwritten slot of the newest sector.
    slot_ = kFlightPerSector;
    for (size_t i = 0; i < kFlightPerSector; i++) {
        uint8_t type;
        if (!st_->read(cur_ * kFlightSector + (i + 1) * kFlightRecLen, &type, 1)) break;
        if (type == 0xFF) {
            slot_ = i;
            break;
        }
    }
    return true;
}

bool FlightLog::append(const FlightRec& r) {
    if (!st_ || r.type == 0xFF) return false;
    if (cur_ < 0 || slot_ >= kFlightPerSector) {
        size_t next = cur_ < 0 ? 0 : (static_cast<size_t>(cur_) + 1) % sectors_;
        if (!st_->erase_sector(next)) return false;
        SectorHeader h;
        memset(&h, 0, sizeof h);
        h.magic = kMagic;
        h.seq = seq_ + 1;
        if (!st_->write(next * kFlightSector, &h, sizeof h)) return false;
        cur_ = static_cast<int>(next);
        seq_ = h.seq;
        slot_ = 0;
    }
    if (!st_->write(cur_ * kFlightSector + (slot_ + 1) * kFlightRecLen, &r, sizeof r)) return false;
    slot_++;
    return true;
}

size_t FlightLog::for_each(Visit fn, void* ctx) {
    if (!st_ || cur_ < 0) return 0;
    size_t n = 0;
    // The sector after the current one is the oldest (if it was ever written).
    for (size_t k = 1; k <= sectors_; k++) {
        size_t s = (static_cast<size_t>(cur_) + k) % sectors_;
        uint32_t seq;
        if (!header(s, &seq)) continue;
        // Only sectors of this run of sequence numbers (older junk with a valid-looking header
        // cannot be newer than the current sector).
        if (seq > seq_ || seq_ - seq >= sectors_) continue;
        for (size_t i = 0; i < kFlightPerSector; i++) {
            FlightRec r;
            if (!st_->read(s * kFlightSector + (i + 1) * kFlightRecLen, &r, sizeof r)) return n;
            if (r.type == 0xFF) break;
            n++;
            if (fn && !fn(r, ctx)) return n;
        }
    }
    return n;
}

size_t FlightLog::count() { return for_each(nullptr, nullptr); }

bool FlightLog::clear() {
    if (!st_) return false;
    bool ok = true;
    for (size_t s = 0; s < sectors_; s++) {
        uint32_t seq;
        if (header(s, &seq)) ok = st_->erase_sector(s) && ok;
    }
    cur_ = -1;
    seq_ = 0;
    slot_ = 0;
    return ok;
}

}  // namespace wt
