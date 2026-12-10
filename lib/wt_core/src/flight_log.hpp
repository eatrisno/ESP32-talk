#pragma once
// Flight recorder: a ring of fixed 32-byte records in raw flash, so a day on the mountain can be
// read back afterwards (console `flog`) and survives resets and power loss.
//
// The partition is split into 4096-byte sectors. A sector in use starts with a 32-byte header
// (magic, sequence number); 127 records follow. When a sector is full the next one (wrapping) is
// erased and takes the next sequence number, so the oldest sector is the one overwritten.
// A record whose first byte is 0xFF is unwritten: the end of the log.
//
// No ESP-IDF here: the flash is behind FlightStorage, so the format is tested on the host.
#include <cstddef>
#include <cstdint>

namespace wt {

constexpr size_t kFlightSector = 4096;
constexpr size_t kFlightRecLen = 32;
constexpr size_t kFlightPerSector = kFlightSector / kFlightRecLen - 1;  // 127, slot 0 is the header
constexpr int    kFlightPeers = 4;

enum FlightType : uint8_t {
    FLIGHT_BOOT  = 1,   // once per boot
    FLIGHT_PEERS = 2,   // which node each of the 4 peer columns of FLIGHT_LINK is
    FLIGHT_LINK  = 3,   // periodic: links, voice delivery, health
    FLIGHT_EVENT = 4,
};

enum FlightEvent : uint8_t {
    FEV_PEER_ONLINE = 1,    // a = node id
    FEV_PEER_OFFLINE = 2,   // a = node id
    FEV_TALK_TIMEOUT = 3,
    FEV_HEADSET_ON = 4,
    FEV_HEADSET_OFF = 5,
    FEV_CODEC_FALLBACK = 6, // a = overs that fell back to ADPCM so far
    FEV_MARKER = 7,         // the user pressed "ping": something to look at here
    FEV_PONG = 8,           // a = node id, b = rssi (low 8 bits, signed) | rtt ms << 8
    FEV_SOS_ON = 9,
    FEV_SOS_OFF = 10,
    FEV_SOS_HEARD = 11,     // a = node id
    FEV_PAIRED = 12,        // a = nodes in the group
    FEV_LOG_DROPPED = 13,   // a = records lost because the write queue was full
    FEV_REPLAY = 14,        // last-message replay played
    FEV_LOCK = 16,          // buttons locked (a = 1) / unlocked (a = 0)
    FEV_REPEATER = 15,      // repeater mode switched from the menu: a = 1 on, 0 off
};

// LINK flags
constexpr uint8_t kFlSending = 0x01, kFlReceiving = 0x02, kFlHeadset = 0x04, kFlSos = 0x08;
// bits 4..7: peer column 0..3 is reached through a relay

#pragma pack(push, 1)
struct FlightPeer {
    int8_t  rssi;       // dBm of the last packet, 0 = not heard in this period's window (offline)
    uint8_t played;     // voice frames of this node played in the period (40 ms each)
    uint8_t concealed;  // ... and frames that never arrived (concealed)
    uint8_t gap;        // longest run of concealed frames
};
struct FlightRec {
    uint8_t  type = 0xFF;
    uint8_t  flags = 0;
    uint16_t boot = 0;      // boot counter (low 16 bits): orders records of different boots
    uint32_t t_ms = 0;      // uptime
    union {
        uint8_t raw[24];
        struct {
            uint8_t  reason;       // esp_reset_reason()
            uint8_t  crashed;
            uint16_t pad;
            uint32_t session, boots, crashes;
        } boot_info;
        struct { uint32_t id[kFlightPeers]; } peers;
        struct {
            int8_t   temp_c;
            uint16_t volt_mv;      // 0 = not wired
            uint16_t heap_min16;   // lowest free internal RAM so far, in 16-byte units
            uint8_t  enc_max_ms;   // slowest voice encode so far
            uint8_t  rx_drop;      // new since the last record (saturates at 255)
            uint8_t  tx_fail;
            FlightPeer peer[kFlightPeers];
        } link;
        struct { uint8_t code; uint8_t pad[3]; uint32_t a; int32_t b; } event;
    };
    FlightRec() : raw{} {}
};
#pragma pack(pop)
static_assert(sizeof(FlightRec) == kFlightRecLen, "flight record is 32 bytes");

class FlightStorage {
public:
    virtual ~FlightStorage() = default;
    virtual bool read(size_t off, void* out, size_t len) = 0;
    virtual bool write(size_t off, const void* data, size_t len) = 0;
    virtual bool erase_sector(size_t index) = 0;  // slow (tens of ms): 4096 bytes to 0xFF
};

class FlightLog {
public:
    // Finds the end of the log. sectors = partition size / 4096 (at least 2).
    bool begin(FlightStorage* st, size_t sectors);
    bool ready() const { return st_ != nullptr; }
    // Appends one record. May erase a sector first (see next_needs_erase()).
    bool append(const FlightRec& r);
    // The next append() has to erase a sector: do it while nothing time-critical runs.
    bool next_needs_erase() const { return ready() && (cur_ < 0 || slot_ >= kFlightPerSector); }
    // Oldest to newest. The callback returns false to stop. Returns the records visited.
    using Visit = bool (*)(const FlightRec& r, void* ctx);
    size_t for_each(Visit fn, void* ctx);
    size_t count();
    // Forgets everything (erases the sectors in use).
    bool clear();
    size_t capacity() const { return sectors_ * kFlightPerSector; }

private:
    bool header(size_t sector, uint32_t* seq);
    FlightStorage* st_ = nullptr;
    size_t sectors_ = 0;
    int cur_ = -1;          // sector being written, -1 = log empty
    uint32_t seq_ = 0;      // its sequence number
    size_t slot_ = 0;       // next free record slot in it (0..kFlightPerSector)
};

}  // namespace wt
